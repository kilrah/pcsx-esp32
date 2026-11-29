/*
 * (C) Gražvydas "notaz" Ignotas, 2025
 *
 * This work is licensed under the terms of any of these licenses
 * (at your option):
 *  - GNU GPL, version 2 or later.
 *  - GNU LGPL, version 2.1 or later.
 * See the COPYING file in the top-level directory.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "gpu.h"
#include "gpu_async.h"
#include "gpu_timing.h"
#include "../../include/arm_features.h"
#include "../../include/compiler_features.h"
#include "../../frontend/pcsxr-threads.h"
#include "../../frontend/plugin_lib.h"

//#define agpu_log gpu_log
#define agpu_log(...)

// these constants must be power of 2
#define AGPU_BUF_LEN    (128*1024/4u)
#define AGPU_BUF_MASK   (AGPU_BUF_LEN - 1)
#define AGPU_AREAS_CNT  8u
#define AGPU_AREAS_MASK (AGPU_AREAS_CNT - 1)
// queued flips not yet converted; bounds the display latency
#define AGPU_FLIPS_MAX  2u

#ifndef min
#define min(a, b) ((b) < (a) ? (b) : (a))
#endif

// must be in 0xc0...0xdf range that can't appear in thread's real cmd stream;
// must be at least 3 words due to cmd_lengths[]
#define FAKECMD_SCREEN_CHANGE 0xdfu
#define FAKECMD_SET_INTERLACE 0xdeu
#define FAKECMD_DMA_WRITE     0xddu
#define FAKECMD_BREAK         0xdcu
#define FAKECMD_FLIP          0xdbu
#define FAKECMD_SET_FIELD     0xdau

#if defined(__aarch64__) || defined(HAVE_ARMV7)
#define BARRIER() __asm__ __volatile__ ("dmb ishst" ::: "memory")
#elif defined(HAVE_ARMV6)
#define BARRIER() __asm__ __volatile__ ("mcr p15, 0, %0, c7, c10, 5" :: "r"(0) : "memory")
#elif defined(__riscv)
// RVWMO: shared positions are read with acquire and written with release
// WRPOS supplies the release fence.
#define BARRIER() __asm__ __volatile__ ("" ::: "memory")
static inline uint32_t rdpos_acquire(const uint32_t *pos)
{
  uint32_t v = *(const volatile uint32_t *)pos;
  __asm__ __volatile__ ("fence r,rw" ::: "memory");
  return v;
}
#define RDPOS(pos_) rdpos_acquire(&(pos_))
#define WRPOS(pos_, d_) do { \
  __asm__ __volatile__ ("fence rw,w" ::: "memory"); \
  *(volatile uint32_t *)&(pos_) = (d_); \
} while (0)
#else
#define BARRIER() __asm__ __volatile__ ("" ::: "memory")
#endif
#ifndef RDPOS
#define RDPOS(pos_) *(volatile uint32_t *)&(pos_)
#define WRPOS(pos_, d_) *(volatile uint32_t *)&(pos_) = (d_)
#endif

enum waitmode {
  waitmode_none = 0,
  waitmode_progress,
  waitmode_target,
  waitmode_full,
  waitmode_flip,
};

struct pos_drawarea {
  uint32_t pos;
  uint16_t x0, y0;
  uint16_t x1, y1;
};

struct psx_gpu_async
{
  uint32_t pos_added;
  uint32_t pos_used;
  uint32_t pos_target;
  enum waitmode wait_mode;
  uint32_t idle;
  uint32_t exit;
  sthread_t *thread;
  slock_t *lock;
  scond_t *cond_use;
  scond_t *cond_add;
  uint32_t ex_regs[8]; // state at render time, native endian
  uint32_t cmd_buffer[AGPU_BUF_LEN];
  uint32_t pos_area;
  uint32_t flips_added, flips_done; // flips_done is updated under lock
  struct pos_drawarea draw_areas[AGPU_AREAS_CNT];
  struct {
    int src_x, src_y;
  } delayed_flip;
};

// cmd_* must be at least 3 words long
union cmd_screen_change
{
  uint32_t u32s[4];
  struct {
    uint32_t cmd;
    short x, y;
    short src_x, src_y;
    short hres, vres;
  };
};

union cmd_set_interlace
{
  uint32_t u32s[3];
  struct {
    uint32_t cmd;
    int enable, is_odd;
  };
};

union cmd_set_field
{
  uint32_t u32s[5];
  struct {
    uint32_t cmd;
    int mode, i480, d, reset;
  };
};

union cmd_dma_write
{
  uint32_t u32s[3];
  struct {
    uint32_t cmd;
    short x, y, w, h;
  };
};

struct cmd_break
{
  uint32_t u32s[3];
};

// copied out before use, the queue only keeps 4 byte alignment
struct cmd_flip
{
  uint32_t cmd;
  const struct pl_vout_async *ops;
  struct pl_vout_frame frame;
};

// a flip whose convert goes on after it (pl_vout_async.flip returned nonzero)
struct pending_flip
{
  const struct pl_vout_async *ops;
  int parity; // of the VRAM rows the convert reads
  int mode;   // ilace_mode of the frame
};

static int noinline do_notify_screen_change(struct psx_gpu *gpu,
    const union cmd_screen_change *cmd);
static int do_set_interlace(struct psx_gpu *gpu,
    const union cmd_set_interlace *cmd);
static int do_set_field(const union cmd_set_field *cmd);
static int do_dma_write(struct psx_gpu *gpu,
    const union cmd_dma_write *cmd, uint32_t pos);
static int do_flip(const void *list, struct pending_flip *pending);
static void gpu_async_sync_nocheck(struct psx_gpu *gpu);
static uint32_t draw_pending(struct psx_gpu_async *agpu, uint32_t pos,
    const struct pending_flip *f, int *renderer_dirty);

static void run_thread_nolock(struct psx_gpu_async *agpu)
{
  if (agpu->idle) {
    agpu->idle = 0;
    scond_signal(agpu->cond_use);
    //agpu_log(&gpu, "%u/%u kick\n", RDPOS(agpu->pos_used), agpu->pos_added);
  }
}

#define FULL_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)

// pair with the idle store and queue recheck before the thread sleeps
static void run_thread(struct psx_gpu_async *agpu)
{
  FULL_FENCE();
  if (!RDPOS(agpu->idle))
    return;
  slock_lock(agpu->lock);
  run_thread_nolock(agpu);
  slock_unlock(agpu->lock);
}

static int calc_space_for_add(struct psx_gpu_async *agpu, uint32_t pos_added)
{
  int space = AGPU_BUF_LEN - (pos_added - RDPOS(agpu->pos_used));
  assert(space >= 0);
  assert(space <= AGPU_BUF_LEN);
  return space;
}

// adds everything or nothing, else we may get incomplete cmd
static int do_add_pos(struct psx_gpu_async *agpu, const void *list, int list_words,
    uint32_t *pos_added_)
{
  int pos, space, left, retval = 0;
  uint32_t pos_added = *pos_added_;

  assert(list_words < AGPU_BUF_LEN);
  space = calc_space_for_add(agpu, pos_added);
  if (space < list_words)
    return 0;

  pos = pos_added & AGPU_BUF_MASK;
  left = AGPU_BUF_LEN - pos;
  if (left < list_words) {
    memset(&agpu->cmd_buffer[pos], 0, left * 4);
    pos_added += left;
    pos = 0;
    space = calc_space_for_add(agpu, pos_added);
  }
  if (space >= list_words) {
    memcpy(&agpu->cmd_buffer[pos], list, list_words * 4);
    pos_added += list_words;
    retval = list_words;
  }
  *pos_added_ = pos_added;
  return retval;
}

static int do_add(struct psx_gpu_async *agpu, const void *list, int list_words)
{
  uint32_t pos_added = agpu->pos_added;
  int ret = do_add_pos(agpu, list, list_words, &pos_added);
  BARRIER();
  WRPOS(agpu->pos_added, pos_added);
  return ret;
}

static void do_add_with_wait(struct psx_gpu_async *agpu,
    const void *list, int list_words)
{
  for (;;)
  {
    if (do_add(agpu, list, list_words))
      break;
    slock_lock(agpu->lock);
    run_thread_nolock(agpu);
    while (list_words > AGPU_BUF_LEN - (agpu->pos_added - RDPOS(agpu->pos_used))) {
      assert(!agpu->idle);
      assert(agpu->wait_mode == waitmode_none);
      agpu->wait_mode = waitmode_progress;
      scond_wait(agpu->cond_add, agpu->lock);
    }
    slock_unlock(agpu->lock);
  }
}

static void add_draw_area(struct psx_gpu_async *agpu, uint32_t pos, int force,
    uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
  uint32_t pos_area = agpu->pos_area;
  if (pos - agpu->draw_areas[pos_area].pos > 1u || force)
    pos_area = agpu->pos_area = (pos_area + 1) & AGPU_AREAS_MASK;
  agpu->draw_areas[pos_area].pos = pos;
  agpu->draw_areas[pos_area].x0 = x0;
  agpu->draw_areas[pos_area].y0 = y0;
  agpu->draw_areas[pos_area].x1 = x1;
  agpu->draw_areas[pos_area].y1 = y1;
}

static void add_draw_area_e(struct psx_gpu_async *agpu, uint32_t pos, int force,
    const uint32_t *ex_regs)
{
  add_draw_area(agpu, pos, force,
       ex_regs[3] & 0x3ff,       (ex_regs[3] >> 10) & 0x1ff,
      (ex_regs[4] & 0x3ff) + 1, ((ex_regs[4] >> 10) & 0x1ff) + 1);
}

int gpu_async_do_cmd_list(struct psx_gpu *gpu, const uint32_t *list_data, int list_len,
 int *cpu_cycles_sum_out, int *cpu_cycles_last, int *last_cmd, int *vram_dirty)
{
  int cyc_sum = 0, cyc = *cpu_cycles_last;
  struct psx_gpu_async *agpu = gpu->async;
  int pos_handled = 0, dst_can_add = 1;
  int cmd = -1, pos = 0, len;
  int rendered_anything = 0;
  int insert_break = 0;
  uint32_t pos_added;

  assert(agpu);
  pos_added = agpu->pos_added;
  if (RDPOS(agpu->idle) && pos_added == RDPOS(agpu->pos_used)) {
    // do the cheap stuff directly to avoid thread wakeup/sync
    for (; pos < list_len; pos++) {
      uint32_t ecmd = LE32TOH(list_data[pos]);
      cmd = ecmd >> 24;
      if (cmd < 2)
        continue;
      if ((cmd & 0xf8) != 0xe0)
        break;
      if (gpu->ex_regs[cmd & 7] == ecmd)
        continue;
      gpu->ex_regs[cmd & 7] = ecmd;
      if (cmd == 0xe3 || cmd == 0xe4)
        add_draw_area_e(agpu, pos_added, 0, gpu->ex_regs);
    }
    pos_handled = pos;
    if (pos)
      renderer_do_cmd_list((uint32_t *)list_data, pos, agpu->ex_regs, &cyc_sum, &cyc, &cmd);
  }

  for (; pos < list_len; pos += len)
  {
    const uint32_t *list = list_data + pos;
    const int16_t *slist = (void *)list;
    const struct pos_drawarea *darea;
    int rendered = 1, skip = 0, cyc_tmp;
    int num_vertexes, x, y, w, h;

    cmd = LE32TOH(list[0]) >> 24;
    len = 1 + cmd_lengths[cmd];
    if (pos + len > list_len) {
      cmd = -1;
      break; // incomplete cmd
    }

    switch (cmd) {
      case 0x02:
        x =  (LE16TOH(slist[2]) & 0x3ff) & ~0xf;
        y =   LE16TOH(slist[3]) & 0x1ff;
        w = ((LE16TOH(slist[4]) & 0x3ff) + 0xf) & ~0xf;
        h =   LE16TOH(slist[5]) & 0x1ff;
        darea = &agpu->draw_areas[agpu->pos_area];
        if (x < darea->x0 || x + w > darea->x1 || y < darea->y0 || y + h > darea->y1) {
          // let sync_scanout() know about changes outside of drawing area
          agpu_log(gpu, "agpu: fill %d,%d %dx%d vs area %d,%d %dx%d\n", x, y, w, h,
            darea->x0, darea->y0, darea->x1 - darea->x0, darea->y1 - darea->y0);
          add_draw_area(agpu, pos_added, 1, x, y, x + w, y + h);
          add_draw_area_e(agpu, pos_added + 1, 1, gpu->ex_regs);
        }
        gput_sum(cyc_sum, cyc, gput_fill(w, h));
        break;
      case 0x1f: // irq?
        goto breakloop;
      case 0x20 ... 0x23: gput_sum(cyc_sum, cyc, gput_poly_base());    break;
      case 0x24 ... 0x27: gput_sum(cyc_sum, cyc, gput_poly_base_t());  goto do_texpage;
      case 0x28 ... 0x2b: gput_sum(cyc_sum, cyc, gput_quad_base());    break;
      case 0x2c ... 0x2f: gput_sum(cyc_sum, cyc, gput_quad_base_t());  goto do_texpage;
      case 0x30 ... 0x33: gput_sum(cyc_sum, cyc, gput_poly_base_g());  break;
      case 0x34 ... 0x37: gput_sum(cyc_sum, cyc, gput_poly_base_gt()); goto do_texpage;
      case 0x38 ... 0x3b: gput_sum(cyc_sum, cyc, gput_quad_base_g());  break;
      case 0x3c ... 0x3f: gput_sum(cyc_sum, cyc, gput_quad_base_gt());
      do_texpage:
        gpu->ex_regs[1] &= ~0x1ff;
        gpu->ex_regs[1] |= (LE32TOH(list[4 + ((cmd >> 4) & 1)]) >> 16) & 0x1ff;
        break;
      case 0x40 ... 0x47:
        gput_sum(cyc_sum, cyc, gput_line(0));
        break;
      case 0x48 ... 0x4F:
        for (num_vertexes = 2; ; num_vertexes++)
        {
          gput_sum(cyc_sum, cyc, gput_line(0));
          if (pos + num_vertexes + 1 >= list_len) {
            cmd = -1;
            goto breakloop;
          }
          if ((list[num_vertexes + 1] & LE32TOH(0xf000f000)) == LE32TOH(0x50005000))
            break;
        }
        len += (num_vertexes - 2);
        break;
      case 0x50 ... 0x57:
        gput_sum(cyc_sum, cyc, gput_line(0));
        break;
      case 0x58 ... 0x5f:
        for (num_vertexes = 2; ; num_vertexes++)
        {
          gput_sum(cyc_sum, cyc, gput_line(0));
          if (pos + num_vertexes*2 >= list_len) {
            cmd = -1;
            goto breakloop;
          }
          if ((list[num_vertexes * 2] & LE32TOH(0xf000f000)) == LE32TOH(0x50005000))
            break;
        }
        len += (num_vertexes - 2) * 2;
        break;
      case 0x60 ... 0x63:
        w = LE16TOH(slist[4]) & 0x3FF;
        h = LE16TOH(slist[5]) & 0x1FF;
        gput_sum(cyc_sum, cyc, gput_sprite(w, h));
        break;
      case 0x64 ... 0x67:
        w = LE16TOH(slist[6]) & 0x3FF;
        h = LE16TOH(slist[7]) & 0x1FF;
        gput_sum(cyc_sum, cyc, gput_sprite(w, h));
        break;
      case 0x68 ... 0x6b: gput_sum(cyc_sum, cyc, gput_sprite(1, 1));   break;
      case 0x70 ... 0x73:
      case 0x74 ... 0x77: gput_sum(cyc_sum, cyc, gput_sprite(8, 8));   break;
      case 0x78 ... 0x7b:
      case 0x7C ... 0x7f: gput_sum(cyc_sum, cyc, gput_sprite(16, 16)); break;
      case 0x80 ... 0x9f: // vid -> vid
        rendered = do_vram_copy_pre(gpu, list, &cyc_tmp);
        gput_sum(cyc_sum, cyc, cyc_tmp);
        if (!rendered) {
          skip = 1;
          break;
        }
        x =   LE16TOH(slist[4]) & 0x3ff;
        y =   LE16TOH(slist[5]) & 0x1ff;
        w = ((LE16TOH(slist[6]) - 1) & 0x3ff) + 1;
        h = ((LE16TOH(slist[7]) - 1) & 0x1ff) + 1;
        darea = &agpu->draw_areas[agpu->pos_area];
        if ((w > 2 || h > 1) &&
            (x < darea->x0 || x + w > darea->x1 || y < darea->y0 || y + h > darea->y1))
        {
          add_draw_area(agpu, pos_added, 1, x, y, x + w, y + h);
          add_draw_area_e(agpu, pos_added + 1, 1, gpu->ex_regs);
        }
        break;
      case 0xa0 ... 0xbf: // sys -> vid
      case 0xc0 ... 0xdf: // vid -> sys
        goto breakloop;
      case 0xe0 ... 0xe2:
      case 0xe5 ... 0xe7:
        gpu->ex_regs[cmd & 7] = LE32TOH(list[0]);
        rendered = 0;
        break;
      case 0xe3:
      case 0xe4:
        rendered = 0;
        if (gpu->ex_regs[cmd & 7] == LE32TOH(list[0])) {
          skip = 1;
          break;
        }
        gpu->ex_regs[cmd & 7] = LE32TOH(list[0]);
        add_draw_area_e(agpu, pos_added, 0, gpu->ex_regs);
        insert_break = 1;
        break;
      default:
        rendered = 0;
        skip = 1;
        break;
    }
    rendered_anything |= rendered;
    if (dst_can_add) {
      if (!skip) {
        int added = dst_can_add = do_add_pos(agpu, list, len, &pos_added);
        pos_handled += added;
      }
      else
        pos_handled += len;
    }
  }
breakloop:
  *cpu_cycles_sum_out += cyc_sum;
  *cpu_cycles_last = cyc;
  *last_cmd = cmd;
  *vram_dirty |= rendered_anything;

  if (unlikely(rendered_anything && agpu->delayed_flip.src_x != -1))
    gpu_async_try_delayed_flip(gpu, 1);
  BARRIER();
  WRPOS(agpu->pos_added, pos_added);
  if (pos_handled && (rendered_anything || pos_handled < pos))
    run_thread(agpu);
  if (pos_handled < pos) {
    // note: this is poorly implemented (wrong pos_added for draw_areas)
    int left = pos - pos_handled;
    agpu_log(gpu, "agpu: full %d left %d\n", agpu->pos_added - agpu->pos_used, left);
    do_add_with_wait(agpu, list_data + pos_handled, left);
  }
  if (insert_break) {
    struct cmd_break cmdb = {{ HTOLE32(FAKECMD_BREAK << 24), }};
    do_add(agpu, cmdb.u32s, sizeof(cmdb.u32s) / sizeof(cmdb.u32s[0]));
  }
  return pos;
}

// command cycles; 0 rejects the command, 1 marks state commands,
// 2 marks rectangles with a variable size.
static const uint8_t node_cycles[256] = {
  [0x20 ... 0x23] = gput_poly_base(),    [0x24 ... 0x27] = gput_poly_base_t(),
  [0x28 ... 0x2b] = gput_quad_base(),    [0x2c ... 0x2f] = gput_quad_base_t(),
  [0x30 ... 0x33] = gput_poly_base_g(),  [0x34 ... 0x37] = gput_poly_base_gt(),
  [0x38 ... 0x3b] = gput_quad_base_g(),  [0x3c ... 0x3f] = gput_quad_base_gt(),
  [0x40 ... 0x47] = gput_line(0),        [0x50 ... 0x57] = gput_line(0),
  [0x60 ... 0x67] = 2,                   [0x68 ... 0x6b] = gput_sprite(1, 1),
  [0x70 ... 0x77] = gput_sprite(8, 8),   [0x78 ... 0x7f] = gput_sprite(16, 16),
  [0xe0 ... 0xe2] = 1,                   [0xe5 ... 0xe7] = 1,
};

// skip leading no-ops and unchanged state; return -1 if a command
// needs the full path or extends beyond the node. Not inlined, so that
// gpu_async_dma_chain() in IRAM keeps only the one-command path.
static int noinline node_start(const struct psx_gpu *gpu, const uint32_t *list,
 int len)
{
  int start, pos, cmd;

  // words that do_cmd_buffer() skips
  for (start = 0; start < len; start++) {
    uint32_t ecmd = LE32TOH(list[start]);
    cmd = ecmd >> 24;
    if (cmd < 0x20 && cmd != 0x02 && cmd != 0x1f)
      continue;
    if ((cmd & 0xf8) == 0xe0 && gpu->ex_regs[cmd & 7] == ecmd)
      continue;
    break;
  }
  for (pos = start; pos < len; pos += 1 + cmd_lengths[cmd]) {
    cmd = LE32TOH(list[pos]) >> 24;
    if (!node_cycles[cmd] || pos + 1 + cmd_lengths[cmd] > len)
      return -1;
  }
  return start;
}

// one command of 1-12 words
static inline void copy_cmd(uint32_t *dst, const uint32_t *c, int n)
{
  switch (n) {
    case 12: dst[11] = c[11]; // fallthrough
    case 11: dst[10] = c[10]; // fallthrough
    case 10: dst[9] = c[9];   // fallthrough
    case 9:  dst[8] = c[8];   // fallthrough
    case 8:  dst[7] = c[7];   // fallthrough
    case 7:  dst[6] = c[6];   // fallthrough
    case 6:  dst[5] = c[5];   // fallthrough
    case 5:  dst[4] = c[4];   // fallthrough
    case 4:  dst[3] = c[3];   // fallthrough
    case 3:  dst[2] = c[2];   // fallthrough
    case 2:  dst[1] = c[1];   // fallthrough
    default: dst[0] = c[0];
  }
}

// copy accepted commands with their timing and register updates;
// return nonzero if any command draws. Not inlined, as node_start().
static int noinline node_cmds(struct psx_gpu *gpu, uint32_t *dst,
 const uint32_t *list, int len, int *cyc_sum_p, int *cyc_p)
{
  int cyc_sum = *cyc_sum_p, cyc = *cyc_p;
  int rendered_anything = 0;
  int pos, cmd, k, n;

  for (pos = 0; pos < len; pos += n) {
    const uint32_t *c = list + pos;
    const int16_t *slist = (const void *)c;

    cmd = LE32TOH(c[0]) >> 24;
    n = 1 + cmd_lengths[cmd];
    copy_cmd(dst + pos, c, n);
    k = node_cycles[cmd];
    if (k == 1) {
      gpu->ex_regs[cmd & 7] = LE32TOH(c[0]);
      continue;
    }
    if (k == 2) {
      int i = cmd & 4 ? 6 : 4;
      k = gput_sprite(LE16TOH(slist[i]) & 0x3FF, LE16TOH(slist[i + 1]) & 0x1FF);
    }
    gput_sum(cyc_sum, cyc, k);
    if ((cmd & 0xe4) == 0x24) {
      gpu->ex_regs[1] &= ~0x1ff;
      gpu->ex_regs[1] |= (LE32TOH(c[4 + ((cmd >> 4) & 1)]) >> 16) & 0x1ff;
    }
    rendered_anything = 1;
  }
  *cyc_sum_p = cyc_sum;
  *cyc_p = cyc;
  return rendered_anything;
}

// queue complete supported nodes without wrapping; leave other nodes to
// GPUdmaChain(). Return 1 if the loop check stops the chain.
int gpu_async_dma_chain(struct psx_gpu *gpu, const uint32_t *rambase,
 uint32_t *addr_p, int *count_p, uint32_t *ld_addr_p, int *ld_count_p,
 int *cycles_sum, int *cycles_last)
{
  struct psx_gpu_async *agpu = gpu->async;
  uint32_t addr = *addr_p, ld_addr = *ld_addr_p, pos_added = agpu->pos_added;
  int count = *count_p, ld_count = *ld_count_p, ret = 0;
  int cyc_sum = 0, cyc = *cycles_last, dirty = 0, space;

  if ((gpu->dma.h && !gpu->dma_start.is_read) ||
      (gpu->frameskip.active && gpu->frameskip.allow) ||
      agpu->delayed_flip.src_x != -1)
    return 0;

  space = calc_space_for_add(agpu, pos_added);
  while ((addr & 0x800000) == 0) {
    const uint32_t *list = rambase + (addr & 0x1fffff) / 4;
    uint32_t hdr = LE32TOH(list[0]);
    int len = hdr >> 24, start = 0, words = 0;

    if (len) {
      uint32_t c0 = LE32TOH(list[1]);
      int k = node_cycles[c0 >> 24];

      // one drawing command filling the node (most nodes): the same result
      // as node_start() and node_cmds()
      if (k >= 2 && len == 1 + cmd_lengths[c0 >> 24]) {
        uint32_t *dst = agpu->cmd_buffer + (pos_added & AGPU_BUF_MASK);
        const uint32_t *c = list + 1;

        if ((pos_added & AGPU_BUF_MASK) + len > AGPU_BUF_LEN)
          break;
        if (space < len && (space = calc_space_for_add(agpu, pos_added)) < len)
          break;
        copy_cmd(dst, c, len);
        if (k == 2) {
          const int16_t *slist = (const void *)c;
          int i = c0 & (4 << 24) ? 6 : 4;
          k = gput_sprite(LE16TOH(slist[i]) & 0x3FF, LE16TOH(slist[i + 1]) & 0x1FF);
        }
        gput_sum(cyc_sum, cyc, k);
        if ((c0 >> 24 & 0xe4) == 0x24) {
          gpu->ex_regs[1] &= ~0x1ff;
          gpu->ex_regs[1] |= (LE32TOH(c[4 + ((c0 >> 28) & 1)]) >> 16) & 0x1ff;
        }
        pos_added += len;
        space -= len;
        dirty = 1;
        BARRIER();
        WRPOS(agpu->pos_added, pos_added);
        run_thread(agpu);
        addr = hdr & 0xffffff;
        preload(rambase + (addr & 0x1fffff) / 4);
        cyc_sum += 10 + 5 + len;
        goto next;
      }
      start = node_start(gpu, list + 1, len);
      if (start < 0)
        break;
      words = len - start;
      // gpu_async_do_cmd_list() takes these directly while the thread is idle
      if (words && (LE32TOH(list[1 + start]) >> 24 & 0xf8) == 0xe0 &&
          RDPOS(agpu->idle) && pos_added == RDPOS(agpu->pos_used))
        break;
      if ((pos_added & AGPU_BUF_MASK) + words > AGPU_BUF_LEN)
        break;
      if (space < words && (space = calc_space_for_add(agpu, pos_added)) < words)
        break;
    }
    addr = hdr & 0xffffff;
    preload(rambase + (addr & 0x1fffff) / 4);
    cyc_sum += 10;
    if (len > 0)
      cyc_sum += 5 + len;
    if (words) {
      int rendered = node_cmds(gpu, agpu->cmd_buffer + (pos_added & AGPU_BUF_MASK),
          list + 1 + start, words, &cyc_sum, &cyc);

      pos_added += words;
      space -= words;
      dirty |= rendered;
      BARRIER();
      WRPOS(agpu->pos_added, pos_added);
      if (rendered)
        run_thread(agpu);
    }
next:
    if (addr == ld_addr) {
      ret = 1;
      break;
    }
    if (count == ld_count) {
      ld_addr = addr;
      ld_count *= 2;
    }
    count++;
  }
  *addr_p = addr;
  *count_p = count;
  *ld_addr_p = ld_addr;
  *ld_count_p = ld_count;
  *cycles_sum += cyc_sum;
  *cycles_last = cyc;
  // frame flags match do_cmd_buffer()
  if (dirty) {
    gpu->state.fb_dirty_display_area |= gpu->state.draw_display_intersect;
    gpu->state.fb_dirty = 1;
  }
  return ret;
}

int gpu_async_try_dma(struct psx_gpu *gpu, const uint32_t *data, int words)
{
  struct psx_gpu_async *agpu = gpu->async;
  int used, w = gpu->dma.w, h = gpu->dma.h;
  uint32_t pos_added = agpu->pos_added;
  union cmd_dma_write cmd;
  int bad = 0;

  if (!agpu)
    return 0;
  // avoid double copying
  used = agpu->pos_added - RDPOS(agpu->pos_used);
  if (RDPOS(agpu->idle) && used == 0)
    return 0;
  // only proceed if there is space to avoid messy sync
  if (AGPU_BUF_LEN - used < sizeof(cmd) / 4 + ((w + 1) / 2) * (h + 1)) {
    agpu_log(gpu, "agpu: dma: used %d\n", used);
    return 0;
  }

  cmd.cmd = HTOLE32(FAKECMD_DMA_WRITE << 24);
  cmd.x = gpu->dma.x; cmd.y = gpu->dma.y;
  cmd.w = gpu->dma.w; cmd.h = gpu->dma.h;
  bad |= !do_add_pos(agpu, cmd.u32s, sizeof(cmd) / 4, &pos_added);
  if (w & 1) {
    // align lines to psx dma word units
    const uint16_t *sdata = (const uint16_t *)data;
    for (; h > 0; sdata += w, h--)
      bad |= !do_add_pos(agpu, sdata, w / 2 + 1, &pos_added);
  }
  else {
    for (; h > 0; data += w / 2, h--)
      bad |= !do_add_pos(agpu, data, w / 2, &pos_added);
  }
  assert(!bad); (void)bad;

  slock_lock(agpu->lock);
  agpu->pos_added = pos_added;
  run_thread_nolock(agpu);
  slock_unlock(agpu->lock);

  return 1;
}

// the thread's progress to pos_used + done, with the lock held
static void publish(struct psx_gpu_async *agpu, int done, int flipped)
{
  WRPOS(agpu->pos_used, agpu->pos_used + done);
  // also read without the lock (gpu_async_sync_flips())
  __atomic_store_n(&agpu->flips_done, agpu->flips_done + flipped, __ATOMIC_RELEASE);
  switch (agpu->wait_mode) {
    case waitmode_flip:
      if (!flipped)
        break;
      agpu->wait_mode = waitmode_none;
      scond_signal(agpu->cond_add);
      break;
    case waitmode_target:
      if ((int32_t)(agpu->pos_used - agpu->pos_target) < 0)
        break;
      // fallthrough
    case waitmode_progress:
      agpu->wait_mode = waitmode_none;
      scond_signal(agpu->cond_add);
      break;
    default:
      break;
  }
}

static STRHEAD_RET_TYPE gpu_async_thread(void *unused)
{
  struct psx_gpu *gpup = &gpu;
  struct psx_gpu_async *agpu = gpup->async;
  int renderer_dirty = 0;

  assert(agpu);
  slock_lock(agpu->lock);
  while (!agpu->exit)
  {
    int len = RDPOS(agpu->pos_added) - agpu->pos_used;
    int pos = agpu->pos_used & AGPU_BUF_MASK;
    int done, cycles_dummy = 0, cmd = -1, flipped = 0, n;
    struct pending_flip pending = { NULL, 0, 0 };
    assert(len >= 0);
    if (len == 0 && !renderer_dirty) {
      switch (agpu->wait_mode) {
        case waitmode_full:
        case waitmode_target:
        case waitmode_flip:
          agpu->wait_mode = waitmode_none;
          scond_signal(agpu->cond_add);
          break;
        case waitmode_none:
          break;
        default:
          assert(0);
      }
      WRPOS(agpu->idle, 1);
      // commands added by a producer that saw idle == 0 (see run_thread())
      FULL_FENCE();
      if (RDPOS(agpu->pos_added) != agpu->pos_used) {
        WRPOS(agpu->idle, 0);
        continue;
      }
      //agpu_log(&gpu, "%u/%u sleep\n", agpu->pos_used, RDPOS(agpu->pos_added));
      scond_wait(agpu->cond_use, agpu->lock);
      continue;
    }
    slock_unlock(agpu->lock);

    if (len == 0 && renderer_dirty) {
      renderer_flush_queues();
      renderer_dirty = 0;
      slock_lock(agpu->lock);
      continue;
    }

    len = min(len, AGPU_BUF_LEN - pos);
    done = renderer_do_cmd_list(agpu->cmd_buffer + pos, len, agpu->ex_regs,
             &cycles_dummy, &cycles_dummy, &cmd);
    renderer_dirty |= done;
    if (done != len) {
      const void *list = agpu->cmd_buffer + pos + done;
      switch (cmd) {
        case 0x80 ... 0x9f:
          done += do_vram_copy(gpup->vram, agpu->ex_regs, list);
          break;
        case FAKECMD_SCREEN_CHANGE:
          done += do_notify_screen_change(gpup, list);
          break;
        case FAKECMD_SET_INTERLACE:
          done += do_set_interlace(gpup, list);
          renderer_dirty = 0;
          break;
        case FAKECMD_SET_FIELD:
          done += do_set_field(list);
          renderer_dirty = 0;
          break;
        case FAKECMD_DMA_WRITE:
          done += do_dma_write(gpup, list, pos + done);
          renderer_dirty = 0;
          break;
        case FAKECMD_BREAK:
          done += sizeof(struct cmd_break) / 4;
          renderer_flush_queues();
          renderer_dirty = 0;
          break;
        case FAKECMD_FLIP:
          n = do_flip(list, &pending);
          renderer_dirty = 0;
          if (pending.ops) {
            // the words before it now; the flip and what is drawn after it
            // only when its convert has ended
            if (done) {
              slock_lock(agpu->lock);
              publish(agpu, done, 0);
              slock_unlock(agpu->lock);
            }
            uint32_t end = draw_pending(agpu, agpu->pos_used + n, &pending,
                &renderer_dirty);
            slock_lock(agpu->lock);
            publish(agpu, end - agpu->pos_used, 1);
            continue;
          }
          done += n;
          flipped = 1;
          break;
        default:
          assert(0);
          if (!done)
            done = 1;
          break;
      }
    }

    assert(done > 0);
    slock_lock(agpu->lock);
    publish(agpu, done, flipped);
  }
  slock_unlock(agpu->lock);
  STRHEAD_RETURN();
}

void gpu_async_notify_screen_change(struct psx_gpu *gpu)
{
  struct psx_gpu_async *agpu = gpu->async;
  union cmd_screen_change cmd;

  if (!agpu)
    return;
  if (RDPOS(agpu->idle) && agpu->pos_added == RDPOS(agpu->pos_used)) {
    renderer_notify_screen_change(&gpu->screen);
    return;
  }
  cmd.cmd = HTOLE32(FAKECMD_SCREEN_CHANGE << 24);
  cmd.x = gpu->screen.x;
  cmd.y = gpu->screen.y;
  cmd.hres = gpu->screen.hres;
  cmd.vres = gpu->screen.vres;
  cmd.src_x = gpu->screen.src_x;
  cmd.src_y = gpu->screen.src_y;
  do_add_with_wait(gpu->async, cmd.u32s, sizeof(cmd) / 4);
}

static int noinline do_notify_screen_change(struct psx_gpu *gpu,
    const union cmd_screen_change *cmd)
{
  struct psx_gpu_screen screen = gpu->screen;
  screen.x = cmd->x;
  screen.y = cmd->y;
  screen.hres = cmd->hres;
  screen.vres = cmd->vres;
  screen.src_x = cmd->src_x;
  screen.src_y = cmd->src_y;
  renderer_notify_screen_change(&screen);
  return sizeof(*cmd) / 4;
}

void gpu_async_set_interlace(struct psx_gpu *gpu, int enable, int is_odd)
{
  struct psx_gpu_async *agpu = gpu->async;
  union cmd_set_interlace cmd;

  if (!agpu)
    return;
  if (RDPOS(agpu->idle) && agpu->pos_added == RDPOS(agpu->pos_used)) {
    renderer_flush_queues();
    renderer_set_interlace(enable, is_odd);
    return;
  }
  cmd.cmd = HTOLE32(FAKECMD_SET_INTERLACE << 24);
  cmd.enable = enable;
  cmd.is_odd = is_odd;
  do_add_with_wait(gpu->async, cmd.u32s, sizeof(cmd) / 4);
}

static int do_set_interlace(struct psx_gpu *gpu,
    const union cmd_set_interlace *cmd)
{
  renderer_flush_queues();
  renderer_set_interlace(cmd->enable, cmd->is_odd);
  return sizeof(*cmd) / 4;
}

void gpu_async_set_field(struct psx_gpu *gpu, int mode, int i480, int d, int reset)
{
  struct psx_gpu_async *agpu = gpu->async;
  union cmd_set_field cmd;

  if (!agpu)
    return;
  if (RDPOS(agpu->idle) && agpu->pos_added == RDPOS(agpu->pos_used)) {
    renderer_flush_queues();
    renderer_set_field(mode, i480, d, reset);
    return;
  }
  cmd.cmd = HTOLE32(FAKECMD_SET_FIELD << 24);
  cmd.mode = mode;
  cmd.i480 = i480;
  cmd.d = d;
  cmd.reset = reset;
  do_add_with_wait(gpu->async, cmd.u32s, sizeof(cmd) / 4);
}

static int do_set_field(const union cmd_set_field *cmd)
{
  renderer_flush_queues();
  renderer_set_field(cmd->mode, cmd->i480, cmd->d, cmd->reset);
  return sizeof(*cmd) / 4;
}

static int do_dma_write(struct psx_gpu *gpu,
    const union cmd_dma_write *cmd, uint32_t pos)
{
  int x = cmd->x, y = cmd->y, w = cmd->w, h = cmd->h;
  struct psx_gpu_async *agpu = gpu->async;
  uint32_t r6 = agpu->ex_regs[6] & 3;
  uint16_t *vram = gpu->vram;
  int stride = (w + 1) / 2;
  int done = 0;

  renderer_flush_queues();

  pos += sizeof(*cmd) / 4u;
  done += sizeof(*cmd) / 4u;
  assert(pos <= AGPU_BUF_LEN);
  for (; h > 0; h--, y++) {
    if (stride > AGPU_BUF_LEN - pos) {
      done += AGPU_BUF_LEN - pos;
      pos = 0;
    }

    y &= 511;
    do_vram_line(vram, x, y, (uint16_t *)&agpu->cmd_buffer[pos], w, 0, r6);
    pos += stride;
    done += stride;
  }
  renderer_update_caches(x, cmd->y, w, cmd->h, 0);
  return done;
}

// the frame is converted after earlier commands, before later ones
void gpu_async_flip(struct psx_gpu *gpu,
    const struct pl_vout_async *ops, const struct pl_vout_frame *frame)
{
  struct psx_gpu_async *agpu = gpu->async;
  struct cmd_flip cmd;

  if (!agpu)
    return;
  slock_lock(agpu->lock);
  while (agpu->flips_added - agpu->flips_done >= AGPU_FLIPS_MAX) {
    run_thread_nolock(agpu);
    assert(agpu->wait_mode == waitmode_none);
    agpu->wait_mode = waitmode_flip;
    scond_wait(agpu->cond_add, agpu->lock);
  }
  slock_unlock(agpu->lock);
  memset(&cmd, 0, sizeof(cmd));
  cmd.cmd = HTOLE32(FAKECMD_FLIP << 24);
  cmd.ops = ops;
  cmd.frame = *frame;
  do_add_with_wait(agpu, &cmd, sizeof(cmd) / 4);
  agpu->flips_added++;
  run_thread(agpu);
}

// pending->ops is set if the convert goes on after the flip
static int do_flip(const void *list, struct pending_flip *pending)
{
  struct cmd_flip cmd;
  int ret;

  memcpy(&cmd, list, sizeof(cmd));
  renderer_flush_queues();
  // the rows drawn last before this flip in queue order
  if (cmd.frame.ilace)
    cmd.frame.field = renderer_get_field();
  ret = cmd.ops->flip(&cmd.frame);
  if (ret) {
    pending->ops = cmd.ops;
    pending->parity = (ret - 1) & 1;
    pending->mode = cmd.frame.ilace_mode;
  }
  return sizeof(cmd) / 4;
}

// Commands that run while a convert reads the VRAM rows of one parity:
// polygons that write only rows of the other parity (the renderer's bob
// form, checked per command as E1 and the field command change it), the
// drawing state E1-E6 and no-ops. Not rectangles, lines or fills (a fill
// may go to other hardware), nor any other command.
static int pending_allows(uint32_t cmd, int parity)
{
  if (cmd >= 0x20 && cmd < 0x40) {
    int rows = renderer_ilace_rows();
    return rows >= 0 && rows != parity;
  }
  return cmd <= 0x01 || (cmd >= 0xe1 && cmd <= 0xe6);
}

// The GPU thread past a flip whose convert reads VRAM, without the
// lock: from pos it runs the commands of pending_allows() one at a time,
// testing before each that the convert still runs, and stops before any
// other command (it runs once, after the finish, as now) or when nothing
// more is queued. The field command of the same mode without a reset also
// runs (it follows each flip). pos is private: pos_used, idle and
// flips_done stay as they are until the caller publishes the returned
// position after the finish, so every wait sees the flip unfinished.
static uint32_t draw_pending(struct psx_gpu_async *agpu, uint32_t pos,
    const struct pending_flip *f, int *renderer_dirty)
{
  unsigned cmds = 0, words = 0;
  enum pl_vout_end end;
  int cycles_dummy = 0, last_cmd;

  for (;;) {
    uint32_t added, cmd;
    uint32_t *list;
    int len;

    if (RDPOS(agpu->exit)) {
      end = PL_VOUT_END_EXIT;
      break;
    }
    if (f->ops->done()) {
      end = PL_VOUT_END_DONE;
      break;
    }
    added = RDPOS(agpu->pos_added);
    if (added == pos) {
      end = PL_VOUT_END_EMPTY;
      break;
    }
    // commands never cross the end of the queue (zeros pad it)
    list = agpu->cmd_buffer + (pos & AGPU_BUF_MASK);
    cmd = LE32TOH(list[0]) >> 24;
    if (cmd == FAKECMD_SET_FIELD) {
      const union cmd_set_field *field = (const void *)list;
      if (field->mode != f->mode || !field->i480 || field->reset) {
        end = PL_VOUT_END_QUEUE;
        break;
      }
      pos += do_set_field(field);
      *renderer_dirty = 0;
      continue;
    }
    if (!pending_allows(cmd, f->parity)) {
      end = cmd >= 0x80 ? PL_VOUT_END_QUEUE : PL_VOUT_END_DRAW;
      break;
    }
    len = 1 + cmd_lengths[cmd];
    assert((pos & AGPU_BUF_MASK) + len <= AGPU_BUF_LEN);
    assert((int32_t)(added - pos) >= len);
    // the renderer takes each of these whole
    if (renderer_do_cmd_list(list, len, agpu->ex_regs,
          &cycles_dummy, &cycles_dummy, &last_cmd) != len) {
      assert(0);
      end = PL_VOUT_END_DRAW;
      break;
    }
    pos += len;
    *renderer_dirty = 1;
    cmds += cmd >= 0x20 && cmd < 0x40;
    words += len;
  }
  f->ops->finish(end, cmds, words);
  return pos;
}

// Before the emulator task shows a frame itself or writes VRAM rows past a
// sync: queued flips end first, with their converts. The queue is drained
// as it is; a delayed flip stays delayed (no new flip is queued here).
void gpu_async_sync_flips(struct psx_gpu *gpu)
{
  struct psx_gpu_async *agpu = gpu->async;

  if (agpu && agpu->flips_added != __atomic_load_n(&agpu->flips_done, __ATOMIC_ACQUIRE))
    gpu_async_sync_nocheck(gpu);
}

static void gpu_async_sync_nocheck(struct psx_gpu *gpu)
{
  struct psx_gpu_async *agpu = gpu->async;

  if (!agpu || (RDPOS(agpu->idle) && agpu->pos_added == RDPOS(agpu->pos_used)))
    return;
  agpu_log(gpu, "agpu: sync %d\n", agpu->pos_added - agpu->pos_used);
  slock_lock(agpu->lock);
  if (agpu->idle && agpu->pos_added != RDPOS(agpu->pos_used)) {
    agpu_log(gpu, "agpu: idle %d\n", agpu->pos_added - agpu->pos_used);
    run_thread_nolock(agpu);
  }
  if (!agpu->idle) {
    assert(agpu->wait_mode == waitmode_none);
    agpu->wait_mode = waitmode_full;
    scond_wait(agpu->cond_add, agpu->lock);
  }
  slock_unlock(agpu->lock);
  assert(agpu->pos_added == agpu->pos_used);
  assert(agpu->idle);
}

void gpu_async_sync(struct psx_gpu *gpu)
{
  struct psx_gpu_async *agpu = gpu->async;

  if (!agpu)
    return;
  if (!RDPOS(agpu->idle) || agpu->pos_added != RDPOS(agpu->pos_used))
    gpu_async_sync_nocheck(gpu);

  if (unlikely(agpu->delayed_flip.src_x != -1)) {
    int src_x = agpu->delayed_flip.src_x;
    agpu_log(gpu, "agpu: delayed_flip 2\n");
    agpu->delayed_flip.src_x = -1;
    vout_update(gpu, src_x, agpu->delayed_flip.src_y);
  }
}

static int calc_scanout_wait(struct psx_gpu *gpu, int so_x0, int so_y0,
    uint32_t *pos_to)
{
  struct psx_gpu_async *agpu = gpu->async;
  int so_x1 = so_x0 + gpu->screen.hres, so_y1 = so_y0 + gpu->screen.vres;
  uint32_t pos;
  int c, i;

  pos = RDPOS(agpu->pos_used);
  if (RDPOS(agpu->idle) && agpu->pos_added == pos)
    return 0;
  i = agpu->pos_area;
  if (agpu->idle)
    // unlikely but possible - do a full sync
    return -1;
  if (so_x1 > 1024 || so_y1 > 512) {
    agpu_log(gpu, "agpu: wrap %d,%d %dx%d\n",
      so_x0, so_y0, so_x1 - so_x0, so_y1 - so_y0);
    return -1;
  }
  else if (agpu->draw_areas[(i+1) & AGPU_AREAS_MASK].pos > pos) {
    agpu_log(gpu, "agpu: oldest draw area %d > %d\n",
      agpu->draw_areas[(i+1) & AGPU_AREAS_MASK].pos, pos);
    return -1;
  }

  for (c = 0, i = agpu->pos_area; c < AGPU_AREAS_CNT;
       c++, i = (i - 1) & AGPU_AREAS_MASK)
  {
    int area_x0 = agpu->draw_areas[i].x0, area_y0 = agpu->draw_areas[i].y0;
    int area_x1 = agpu->draw_areas[i].x1, area_y1 = agpu->draw_areas[i].y1;
    if (so_x1 <= area_x0 || area_x1 <= so_x0)
      /* no x intersect */;
    else if (so_y1 <= area_y0 || area_y1 <= so_y0)
      /* no y intersect */;
    else {
      agpu_log(gpu, "agpu: scanout #%d %d,%d %dx%d hit %d,%d %dx%d\n",
        c, so_x0, so_y0, so_x1 - so_x0, so_y1 - so_y0,
        area_x0, area_y0, area_x1 - area_x0, area_y1 - area_y0);
      break;
    }
    pos = RDPOS(agpu->pos_used);
    if (pos >= agpu->draw_areas[i].pos)
      return 0;
  }
  if (c == 0)
    // newest drawing area hits the scanout - full sync
    return -1;

  i = (i + 1) & AGPU_AREAS_MASK;
  *pos_to = agpu->draw_areas[i].pos + 1;
  return 1;
}

static void do_scanout_wait(struct psx_gpu *gpu, int check_ret, uint32_t target)
{
  struct psx_gpu_async *agpu = gpu->async;
  if (check_ret == 1) {
    agpu_log(gpu, "agpu: wait %d/%d @ %u/%u\n",
        target - RDPOS(agpu->pos_used), agpu->pos_added -
        RDPOS(agpu->pos_used), RDPOS(agpu->pos_used), agpu->pos_added);
    slock_lock(agpu->lock);
    if (!agpu->idle && (int32_t)(agpu->pos_used - target) < 0) {
      assert(agpu->wait_mode == waitmode_none);
      agpu->pos_target = target;
      agpu->wait_mode = waitmode_target;
      scond_wait(agpu->cond_add, agpu->lock);
    }
    slock_unlock(agpu->lock);
  }
  else
    gpu_async_sync_nocheck(gpu);
}

int gpu_async_sync_scanout(struct psx_gpu *gpu)
{
  struct psx_gpu_async *agpu = gpu->async;
  uint32_t target = 0;
  int ret;

  if (!agpu)
    return 0;
  ret = calc_scanout_wait(gpu, gpu->screen.src_x, gpu->screen.src_y, &target);
  if (ret == 0)
    return 0;
  if (gpu->frameskip.set) {
    // delay. Could do it without fskip also, but that would cause frame/input lag
    if (agpu->delayed_flip.src_x != -1)
      agpu_log(gpu, "agpu: missed delayed_flip?\n");
    agpu->delayed_flip.src_x = gpu->screen.src_x;
    agpu->delayed_flip.src_y = gpu->screen.src_y;
    return 1;
  }
  do_scanout_wait(gpu, ret, target);
  return 0;
}

void gpu_async_try_delayed_flip(struct psx_gpu *gpu, int force)
{
  struct psx_gpu_async *agpu = gpu->async;
  uint32_t target = 0;
  int check_ret = 0;

  if (!agpu || agpu->delayed_flip.src_x == -1)
    return;
  check_ret = calc_scanout_wait(gpu, gpu->screen.src_x, gpu->screen.src_y, &target);
  if (force) {
    do_scanout_wait(gpu, check_ret, target);
    check_ret = 0;
  }
  if (check_ret == 0) {
    int src_x = agpu->delayed_flip.src_x;
    agpu_log(gpu, "agpu: delayed_flip %d\n", force);
    agpu->delayed_flip.src_x = -1;
    vout_update(gpu, src_x, agpu->delayed_flip.src_y);
  }
}

void gpu_async_sync_ecmds(struct psx_gpu *gpu)
{
  struct psx_gpu_async *agpu = gpu->async;
  if (!agpu)
    return;
  if (RDPOS(agpu->idle) && agpu->pos_added == RDPOS(agpu->pos_used)) {
    memcpy(agpu->ex_regs + 1, gpu->ex_regs + 1, 6*4);
    add_draw_area_e(agpu, agpu->pos_added, 0, gpu->ex_regs);
    renderer_sync_ecmds(agpu->ex_regs);
    return;
  }
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  uint32_t i, ecmds[8];
  for (i = 1; i <= 6; i++)
    ecmds[i] = HTOLE32(ecmds_[i]);
#else
  const uint32_t *ecmds = gpu->ex_regs;
#endif
  do_add_with_wait(agpu, ecmds + 1, 6);
}

static void psx_gpu_async_free(struct psx_gpu_async *agpu)
{
  agpu->exit = 1;
  if (agpu->lock) {
    slock_lock(agpu->lock);
    if (agpu->cond_use)
      scond_signal(agpu->cond_use);
    slock_unlock(agpu->lock);
  }
  if (agpu->thread) {
    sthread_join(agpu->thread);
    agpu->thread = NULL;
  }
  if (agpu->cond_add) { scond_free(agpu->cond_add); agpu->cond_add = NULL; }
  if (agpu->cond_use) { scond_free(agpu->cond_use); agpu->cond_use = NULL; }
  if (agpu->lock)     { slock_free(agpu->lock); agpu->lock = NULL; }
  free(agpu);
}

void gpu_async_stop(struct psx_gpu *gpu)
{
  if (gpu->async) {
    gpu_async_sync(gpu);
    psx_gpu_async_free(gpu->async);
    gpu->async = NULL;
  }
}

void gpu_async_enable(struct psx_gpu *gpu, int enable)
{
  struct psx_gpu_async *agpu;
  if (enable < 0)
    enable = pcsxr_sthread_core_count > 1;
  if (!gpu->async == !enable)
    return;
  if (!enable) {
    gpu_async_stop(gpu);
    return;
  }

  assert(AGPU_DMA_MAX <= AGPU_BUF_LEN / 2);

  agpu = calloc(1, sizeof(*agpu));
  if (agpu) {
    agpu->delayed_flip.src_x = -1;
    agpu->delayed_flip.src_y = -1;
    agpu->lock = slock_new();
    agpu->cond_add = scond_new();
    agpu->cond_use = scond_new();
    if (agpu->lock && agpu->cond_add && agpu->cond_use) {
      gpu->async = agpu;
      agpu->thread = pcsxr_sthread_create(gpu_async_thread, PCSXRT_GPU);
    }
    if (agpu->thread) {
      gpu_async_sync_ecmds(gpu);
      return;
    }
  }

  SysPrintf("gpu thread init failed\n");
  gpu->async = NULL;
  if (agpu)
    psx_gpu_async_free(agpu);
}

// vim:shiftwidth=2:expandtab
