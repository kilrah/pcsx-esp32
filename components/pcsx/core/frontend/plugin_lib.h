#ifndef __PLUGIN_LIB_H__
#define __PLUGIN_LIB_H__

enum {
	DKEY_SELECT = 0,
	DKEY_L3,
	DKEY_R3,
	DKEY_START,
	DKEY_UP,
	DKEY_RIGHT,
	DKEY_DOWN,
	DKEY_LEFT,
	DKEY_L2,
	DKEY_R2,
	DKEY_L1,
	DKEY_R1,
	DKEY_TRIANGLE,
	DKEY_CIRCLE,
	DKEY_CROSS,
	DKEY_SQUARE,
};
extern int in_type[8];
extern int multitap1;
extern int multitap2;
extern int in_analog_left[8][2];
extern int in_analog_right[8][2];
extern unsigned short in_keystate[8];
extern int in_mouse[8][2];

extern int in_adev[2], in_adev_axis[2][2];
extern int in_adev_is_nublike[2];
extern int in_enable_vibration;

extern void *pl_vout_buf;

extern int g_layer_x, g_layer_y;
extern int g_layer_w, g_layer_h;

void  pl_start_watchdog(void);
void *pl_prepare_screenshot(int *w, int *h, int *bpp);
void  pl_init(void);
void  pl_switch_dispmode(void);
void  pl_force_clear(void);

void  pl_timing_prepare(int is_pal);
void  pl_frame_limit(void);
void  pl_update_layer_size(int w, int h, int fw, int fh);

// for communication with gpulib
// a frame for pl_vout_flip_async, as pl_vout_flip arguments
struct pl_vout_frame {
	const void *vram;	// NULL blanks
	int vram_offset, bgr24;
	int x, y, w, h, dims_changed;
	int out_w, out_h;	// output mode when requested
	int mode_w;		// pl_vout_set_mode raw_w
	int downscale;		// hires modes are drawn without odd lines
	unsigned int frame;	// gpu_frame_count when requested
	int ilace;		// 480-line interlaced frame
	int ilace_mode;		// enum gpu_ilace_mode in use
	int field;		// VRAM row parity drawn last (ilace frames)
};

// why a flip whose convert went on past it (pl_vout_async.flip) ended
enum pl_vout_end {
	PL_VOUT_END_DONE,	// the convert ended
	PL_VOUT_END_DRAW,	// a command that may write the rows it reads
	PL_VOUT_END_QUEUE,	// a copy or other queued work (screen, field, flip...)
	PL_VOUT_END_EMPTY,	// nothing more queued
	PL_VOUT_END_EXIT,	// the GPU thread stops
	PL_VOUT_ENDS
};

// frames converted on the GPU thread, in order with its drawing.
// flip returns 0 when the frame is done, or 1 + the parity of the VRAM rows
// that other hardware still reads for it: the thread may then draw on rows
// of the other parity, asks done() (no wait) whether the read ended, and
// calls finish() once before anything else, with why it ended and the
// commands and words drawn meanwhile. done and finish may be NULL if flip
// never returns nonzero.
struct pl_vout_async {
	int  (*flip)(const struct pl_vout_frame *frame);
	int  (*done)(void);
	void (*finish)(enum pl_vout_end end, unsigned cmds, unsigned words);
};

struct rearmed_cbs {
	void  (*pl_get_layer_pos)(int *x, int *y, int *w, int *h);
	int   (*pl_vout_open)(void);
	void  (*pl_vout_set_mode)(int w, int h, int raw_w, int raw_h, int bpp);
	void  (*pl_vout_flip)(const void *vram, int vram_offset, int bgr24,
			      int x, int y, int w, int h, int dims_changed);
	void  (*pl_vout_close)(void);
	void  (*cspace_blit)(void *dst, const void *src, int bytes);
	void *(*mmap)(unsigned int size);
	void  (*munmap)(void *ptr, unsigned int size);
	// only used by some frontends
	void  (*pl_vout_set_raw_vram)(void *vram);
	void  (*pl_set_gpu_caps)(int caps);
	// emulation related
	void  (*gpu_state_change)(int what, int cycles);
	// some stats, for display by some plugins
	int flips_per_sec, cpu_usage;
	float vsps_cur; // currect vsync/s
	// these are for gles plugin
	unsigned int screen_w, screen_h;
	void *gles_display, *gles_surface;
	// gpu options
	int   frameskip;
	int   fskip_advice;
	int   fskip_force;
	int   fskip_dirty;
	unsigned int *gpu_frame_count;
	unsigned int *gpu_hcnt;
	unsigned int flip_cnt; // increment manually if not using pl_vout_flip
	unsigned char only_16bpp; // platform is 16bpp-only
	unsigned char dithering;  // 0 off, 1 on, 2 force
	unsigned char scale_hires;
	unsigned char alt_flip;
	unsigned char gpu_caps;   // gpu_plugin_caps
	unsigned char gpu_hacks;  // gpu_plugin_hacks
	unsigned char pad[2];
	int   thread_rendering;   // -1 auto, 0 off, 1 on
	struct {
		int   allow_interlace; // 0 off, 1 on, 2 guess, 3 on_db
		int   enhancement_enable;
		int   enhancement_no_main;
		int   enhancement_tex_adj;
	} gpu_neon;
	struct {
		int   dwActFixes;
		float fFrameRateHz;
		int   dwFrameRateTicks;
	} gpu_peops;
	struct {
		int old_renderer;
		int ilace_force;
		int lighting;
		int fast_lighting;
		int blending;
	} gpu_unai;
	struct {
		int   dwActFixes;
		int   bDrawDither, iFilterType, iFrameTexType;
		int   iUseMask, bOpaquePass, bAdvancedBlend, bUseFastMdec;
		int   iVRamSize, iTexGarbageCollection;
	} gpu_peopsgl;
	// misc
	int screen_centering_type;
	int screen_centering_type_default;
	int screen_centering_x;
	int screen_centering_y;
	int screen_centering_h_adj;
	int show_overscan;
	// if set, threaded rendering converts frames on its thread, in order
	// with drawing, instead of pl_vout_flip on the emulation thread
	const struct pl_vout_async *pl_vout_async;
	// 480-line mode: enum gpu_ilace_mode (-1: discard with scale_hires, else progressive)
	int ilace_mode;
};

extern struct rearmed_cbs pl_rearmed_cbs;

enum centering_type { C_AUTO = 0, C_INGAME, C_BORDERLESS, C_MANUAL };

enum gpu_plugin_caps {
	GPU_CAP_OWNS_DISPLAY = (1 << 0),
	GPU_CAP_SUPPORTS_2X = (1 << 1),
};

enum gpu_plugin_hacks {
	GPU_HACK_NEEDS_INTERLACE = (1 << 0),
};

// platform hooks
extern void (*pl_plat_clear)(void);
extern void (*pl_plat_blit)(int doffs, const void *src,
			    int w, int h, int sstride, int bgr24);
extern void (*pl_plat_hud_print)(int x, int y, const char *str, int bpp);

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof(x[0]))
#endif

#endif /* __PLUGIN_LIB_H__ */
