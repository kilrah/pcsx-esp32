/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Keyboard and game controller input for the P4 Nano over its USB serial
   console. The board's LCD shows the game; this window takes the keys. */

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keys.h"
#include "pad.h"
#include "pcsx_serial_protocol.h"
#include "serial.h"

#define WIDTH 240
#define HEIGHT 80
#define DEFAULT_BAUD 2000000u
/* A message the port has not taken for this long shows "stalled". */
#define STALL_MS 500u
/* The longest wait for the last release when quitting */
#define LAST_MS 200u

struct app
{
    const char *path;
    unsigned baud;
    bool reset;
    SDL_atomic_t running;
    SDL_atomic_t connected;
    SDL_atomic_t stalled;
    /* A read or write error: exit status 1 */
    SDL_atomic_t failed;
    SDL_atomic_t buttons;
    SDL_atomic_t focused;
    /* The pad is shared by the serial thread and the window. */
    SDL_mutex *lock;
    struct pad pad;
    int port;
    /* The message being written; out_offset is its size when none */
    uint8_t out[PCSX_SERIAL_MESSAGE_SIZE];
    size_t out_offset;
};

/* Writes what the port takes of the current message. Returns false on a
   port error. */
static bool flush_out(struct app *app)
{
    if (app->out_offset == sizeof(app->out))
        return true;
    int count = serial_write(app->port, app->out + app->out_offset,
            sizeof(app->out) - app->out_offset);
    if (count < 0)
        return false;
    app->out_offset += (size_t)count;
    return true;
}

/* Owns the serial port: prints the device log and sends input. Writes do
   not wait, so a full port never blocks the lock or quitting; a message is
   finished before the next one starts. */
static int serial_main(void *argument)
{
    struct app *app = argument;
    char line[512];
    size_t length = 0;
    uint64_t out_ms = 0;

    if (app->reset)
        serial_reset(app->port);
    SDL_AtomicSet(&app->connected, 1);
    fprintf(stderr, "Serial input on %s\n", app->path);
    while (SDL_AtomicGet(&app->running))
    {
        uint8_t data[256];
        int count = serial_read(app->port, data, sizeof(data));

        if (count < 0)
        {
            fprintf(stderr, "Serial port closed\n");
            SDL_AtomicSet(&app->failed, 1);
            break;
        }
        for (int i = 0; i < count; i++)
        {
            if (data[i] != '\n' && length < sizeof(line) - 1)
            {
                line[length++] = (char)data[i];
                continue;
            }
            if (length && line[length - 1] == '\r')
                length--;
            line[length] = '\0';
            printf("%s\n", line);
            SDL_LockMutex(app->lock);
            unsigned boots = app->pad.boots;
            pad_line(&app->pad, line);
            /* A message from before a new boot is not finished: the new
               firmware did not see its start, and its command is stale. */
            if (app->pad.boots != boots)
                app->out_offset = sizeof(app->out);
            SDL_UnlockMutex(app->lock);
            length = data[i] == '\n' ? 0 : (line[0] = (char)data[i], 1);
        }
        fflush(stdout);
        uint64_t now = SDL_GetTicks64();
        if (app->out_offset == sizeof(app->out))
        {
            SDL_LockMutex(app->lock);
            if (pad_tick(&app->pad, now, (uint16_t)SDL_AtomicGet(&app->buttons),
                    SDL_AtomicGet(&app->focused), app->out))
            {
                app->out_offset = 0;
                out_ms = now;
            }
            SDL_UnlockMutex(app->lock);
        }
        if (!flush_out(app))
        {
            fprintf(stderr, "Serial write failed\n");
            SDL_AtomicSet(&app->failed, 1);
            break;
        }
        SDL_AtomicSet(&app->stalled, app->out_offset < sizeof(app->out)
                && now - out_ms >= STALL_MS);
        if (!count)
            SDL_Delay(2);
    }
    SDL_AtomicSet(&app->connected, 0);
    SDL_AtomicSet(&app->running, 0);
    return 0;
}

static SDL_GameController *open_controller(void)
{
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i))
            return SDL_GameControllerOpen(i);
    return NULL;
}

/* Controller buttons by position: bottom Cross, right Circle, left Square,
   top Triangle. */
static uint16_t controller_mask(SDL_GameController *controller)
{
    static const struct
    {
        SDL_GameControllerButton button;
        uint16_t bit;
    } map[] = {
        {SDL_CONTROLLER_BUTTON_A, PCSX_SERIAL_B},
        {SDL_CONTROLLER_BUTTON_B, PCSX_SERIAL_A},
        {SDL_CONTROLLER_BUTTON_X, PCSX_SERIAL_Y},
        {SDL_CONTROLLER_BUTTON_Y, PCSX_SERIAL_X},
        {SDL_CONTROLLER_BUTTON_BACK, PCSX_SERIAL_SELECT},
        {SDL_CONTROLLER_BUTTON_START, PCSX_SERIAL_START},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, PCSX_SERIAL_L3},
        {SDL_CONTROLLER_BUTTON_RIGHTSTICK, PCSX_SERIAL_R3},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, PCSX_SERIAL_L},
        {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PCSX_SERIAL_R},
        {SDL_CONTROLLER_BUTTON_DPAD_UP, PCSX_SERIAL_UP},
        {SDL_CONTROLLER_BUTTON_DPAD_DOWN, PCSX_SERIAL_DOWN},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, PCSX_SERIAL_LEFT},
        {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, PCSX_SERIAL_RIGHT},
    };
    uint16_t mask = 0;

    if (!controller || !SDL_GameControllerGetAttached(controller))
        return 0;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (SDL_GameControllerGetButton(controller, map[i].button))
            mask |= map[i].bit;
    if (SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16384)
        mask |= PCSX_SERIAL_L2;
    if (SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16384)
        mask |= PCSX_SERIAL_R2;
    return mask;
}

/* The window's buttons: volume down, volume up, home, stop or resume. */
enum button
{
    BUTTON_NONE = -1,
    BUTTON_VOLUME_DOWN,
    BUTTON_VOLUME_UP,
    BUTTON_HOME,
    BUTTON_PAUSE,
    BUTTON_COUNT,
};

static SDL_Rect button_rect(enum button button)
{
    return (SDL_Rect){15 + (int)button * 55, 40, 45, 30};
}

static enum button button_at(int x, int y)
{
    SDL_Point point = {x, y};

    for (int button = 0; button < BUTTON_COUNT; button++)
    {
        SDL_Rect rect = button_rect((enum button)button);

        if (SDL_PointInRect(&point, &rect))
            return (enum button)button;
    }
    return BUTTON_NONE;
}

/* Volume is drawn dim when the board has no speaker. */
static void draw_buttons(SDL_Renderer *renderer, bool stopped, bool no_speaker)
{
    for (int button = 0; button < BUTTON_COUNT; button++)
    {
        SDL_Rect rect = button_rect((enum button)button);
        int cx = rect.x + rect.w / 2, cy = rect.y + rect.h / 2;
        bool volume = button == BUTTON_VOLUME_DOWN || button == BUTTON_VOLUME_UP;

        SDL_SetRenderDrawColor(renderer, 80, 80, 80, 255);
        SDL_RenderDrawRect(renderer, &rect);
        if (volume && no_speaker)
            SDL_SetRenderDrawColor(renderer, 90, 90, 90, 255);
        else
            SDL_SetRenderDrawColor(renderer, 230, 230, 230, 255);
        if (button == BUTTON_HOME)
        {
            SDL_RenderDrawLine(renderer, cx - 9, cy - 1, cx, cy - 9);
            SDL_RenderDrawLine(renderer, cx, cy - 9, cx + 9, cy - 1);
            SDL_Rect body = {cx - 6, cy - 2, 13, 10};
            SDL_RenderDrawRect(renderer, &body);
        }
        else if (button == BUTTON_PAUSE && stopped)
        {
            /* Resume: a triangle */
            for (int x = 0; x < 12; x++)
                SDL_RenderDrawLine(renderer, cx - 5 + x, cy - 8 + x * 2 / 3,
                        cx - 5 + x, cy + 8 - x * 2 / 3);
        }
        else if (button == BUTTON_PAUSE)
        {
            /* Stop: two bars */
            SDL_Rect left = {cx - 6, cy - 8, 4, 17}, right = {cx + 3, cy - 8, 4, 17};
            SDL_RenderFillRect(renderer, &left);
            SDL_RenderFillRect(renderer, &right);
        }
        else
        {
            SDL_RenderDrawLine(renderer, cx - 8, cy, cx + 8, cy);
            if (button == BUTTON_VOLUME_UP)
                SDL_RenderDrawLine(renderer, cx, cy - 8, cx, cy + 8);
        }
    }
}

static unsigned button_command(enum button button)
{
    switch (button)
    {
    case BUTTON_VOLUME_DOWN: return PCSX_SERIAL_COMMAND_VOLUME_DOWN;
    case BUTTON_VOLUME_UP: return PCSX_SERIAL_COMMAND_VOLUME_UP;
    case BUTTON_HOME: return PCSX_SERIAL_COMMAND_HOME;
    case BUTTON_PAUSE: return PAD_PAUSE;
    default: return 0;
    }
}

static unsigned key_command(SDL_Scancode key)
{
    switch (key)
    {
    case SDL_SCANCODE_F5: return PCSX_SERIAL_COMMAND_SAVE_STATE;
    case SDL_SCANCODE_F8: return PCSX_SERIAL_COMMAND_LOAD_STATE;
    case SDL_SCANCODE_F2: return PCSX_SERIAL_COMMAND_STATUS;
    case SDL_SCANCODE_Q: return PCSX_SERIAL_COMMAND_HOME;
    case SDL_SCANCODE_F10: return PAD_PAUSE;
    case SDL_SCANCODE_MINUS:
    case SDL_SCANCODE_KP_MINUS: return PCSX_SERIAL_COMMAND_VOLUME_DOWN;
    case SDL_SCANCODE_EQUALS:
    case SDL_SCANCODE_KP_PLUS: return PCSX_SERIAL_COMMAND_VOLUME_UP;
    default: return 0;
    }
}

static void usage(const char *program)
{
    fprintf(stderr, "Usage: %s PORT [--reset] [--slot 0-9] [--baud RATE]\n", program);
}

int main(int argc, char **argv)
{
    struct app app = {.baud = DEFAULT_BAUD, .port = -1, .out_offset = PCSX_SERIAL_MESSAGE_SIZE};
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    SDL_GameController *controller = NULL;
    SDL_Thread *thread = NULL;
    unsigned slot = 0;
    int code = 1;

    if (argc < 2 || argv[1][0] == '-')
    {
        usage(argv[0]);
        return 1;
    }
    app.path = argv[1];
    for (int i = 2; i < argc; i++)
    {
        char *end;

        if (!strcmp(argv[i], "--reset"))
            app.reset = true;
        else if (!strcmp(argv[i], "--slot") && i + 1 < argc
                && (slot = (unsigned)strtoul(argv[++i], &end, 10)) <= 9 && !*end)
            ;
        else if (!strcmp(argv[i], "--baud") && i + 1 < argc
                && (app.baud = (unsigned)strtoul(argv[++i], &end, 10)) && !*end)
            ;
        else
        {
            usage(argv[0]);
            return 1;
        }
    }
    app.port = serial_open(app.path, app.baud);
    if (app.port < 0)
        return 1;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0)
    {
        fprintf(stderr, "SDL initialization failed: %s\n", SDL_GetError());
        serial_close(app.port);
        return 1;
    }
    app.lock = SDL_CreateMutex();
    pad_init(&app.pad);
    app.pad.slot = slot;
    SDL_AtomicSet(&app.running, 1);
    window = SDL_CreateWindow("PCSX Serial", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            WIDTH, HEIGHT, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!app.lock || !window)
    {
        fprintf(stderr, "Window creation failed: %s\n", SDL_GetError());
        goto cleanup;
    }
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer)
    {
        fprintf(stderr, "Renderer creation failed: %s\n", SDL_GetError());
        goto cleanup;
    }
    SDL_RenderSetLogicalSize(renderer, WIDTH, HEIGHT);
    SDL_RenderSetIntegerScale(renderer, SDL_TRUE);
    controller = open_controller();
    thread = SDL_CreateThread(serial_main, "serial", &app);
    if (!thread)
    {
        fprintf(stderr, "Thread creation failed: %s\n", SDL_GetError());
        goto cleanup;
    }
    while (SDL_AtomicGet(&app.running))
    {
        SDL_Event event;
        char title[256];
        unsigned command = 0;

        while (SDL_PollEvent(&event))
        {
            if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN
                    && event.key.keysym.scancode == SDL_SCANCODE_ESCAPE))
                SDL_AtomicSet(&app.running, 0);
            else if (event.type == SDL_KEYDOWN && !event.key.repeat)
            {
                SDL_Scancode key = event.key.keysym.scancode;

                command = key_command(key);
                if (key == SDL_SCANCODE_F6 || key == SDL_SCANCODE_F7)
                {
                    SDL_LockMutex(app.lock);
                    app.pad.slot = (app.pad.slot + (key == SDL_SCANCODE_F7 ? 1 : 9)) % 10;
                    SDL_UnlockMutex(app.lock);
                }
            }
            else if (event.type == SDL_MOUSEBUTTONDOWN && event.button.button == SDL_BUTTON_LEFT)
                command = button_command(button_at(event.button.x, event.button.y));
            else if (event.type == SDL_CONTROLLERDEVICEADDED && !controller)
                controller = SDL_GameControllerOpen(event.cdevice.which);
            else if (event.type == SDL_CONTROLLERDEVICEREMOVED && controller && event.cdevice.which
                    == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller)))
            {
                SDL_GameControllerClose(controller);
                controller = open_controller();
            }
            else if (event.type == SDL_CONTROLLERBUTTONDOWN
                    && event.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE)
                command = PCSX_SERIAL_COMMAND_HOME;
            if (command && SDL_AtomicGet(&app.connected))
            {
                SDL_LockMutex(app.lock);
                if (!pad_command(&app.pad, command))
                    fprintf(stderr, "Command queue full\n");
                SDL_UnlockMutex(app.lock);
            }
            command = 0;
        }
        /* Without focus nothing is held, also for the controller. */
        bool focused = SDL_GetKeyboardFocus() == window;
        SDL_AtomicSet(&app.focused, focused);
        SDL_AtomicSet(&app.buttons, focused ? pad_keyboard_mask(SDL_GetKeyboardState(NULL))
                | controller_mask(controller) : 0);

        char volume[32] = "";
        SDL_LockMutex(app.lock);
        if (app.pad.speaker == 1)
            snprintf(volume, sizeof(volume), " | volume %d dB", app.pad.volume_db);
        else if (!app.pad.speaker)
            snprintf(volume, sizeof(volume), " | no speaker");
        snprintf(title, sizeof(title), "PCSX Serial | %s | input 0x%04x | slot %u%s%s%s%s",
                !SDL_AtomicGet(&app.connected) ? "closed" : SDL_AtomicGet(&app.stalled)
                ? "stalled" : app.pad.ready ? "connected" : "waiting",
                (unsigned)SDL_AtomicGet(&app.buttons), app.pad.slot,
                app.pad.stopped == 1 ? " | stopped" : "", volume,
                app.pad.result[0] ? " | " : "", app.pad.result);
        bool stopped = app.pad.stopped == 1, no_speaker = !app.pad.speaker;
        SDL_UnlockMutex(app.lock);
        SDL_SetWindowTitle(window, title);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        draw_buttons(renderer, stopped, no_speaker);
        SDL_RenderPresent(renderer);
        SDL_Delay(10);
    }
    code = 0;

cleanup:
    SDL_AtomicSet(&app.running, 0);
    if (thread)
        SDL_WaitThread(thread, NULL);
    if (SDL_AtomicGet(&app.failed))
        code = 1;
    /* A last release within LAST_MS, so nothing stays held until the
       firmware's timeout */
    if (thread && !SDL_AtomicGet(&app.failed) && app.pad.ready)
    {
        uint64_t end = SDL_GetTicks64() + LAST_MS;
        bool queued = false;

        while (SDL_GetTicks64() < end)
        {
            if (!flush_out(&app))
            {
                fprintf(stderr, "Serial write failed\n");
                code = 1;
                break;
            }
            if (app.out_offset < sizeof(app.out))
                SDL_Delay(1);
            else if (queued)
                break;
            else
            {
                pad_tick(&app.pad, SDL_GetTicks64() + PAD_RESEND_MS, 0, false, app.out);
                app.out_offset = 0;
                queued = true;
            }
        }
    }
    serial_close(app.port);
    if (controller)
        SDL_GameControllerClose(controller);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    if (app.lock)
        SDL_DestroyMutex(app.lock);
    SDL_Quit();
    return code;
}
