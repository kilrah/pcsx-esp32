/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_SERIAL_PROTOCOL_H
#define PCSX_SERIAL_PROTOCOL_H

#include <stdint.h>

/* Binary messages on the console UART, between text command lines.
 *
 * Header, 24 bytes, big-endian:
 *   magic:u32, version:u16, type:u16, payload_size:u32,
 *   sequence:u32, timestamp_us:u64
 * INPUT payload, 4 bytes: buttons:u16, command:u16
 *
 * The first magic byte never occurs in text commands. Sequence and timestamp
 * come from the sender; the firmware echoes the sequence in responses. */
#define PCSX_SERIAL_MAGIC 0x89505358u
#define PCSX_SERIAL_VERSION 1u
#define PCSX_SERIAL_HEADER_SIZE 24u
#define PCSX_SERIAL_INPUT_SIZE 4u
#define PCSX_SERIAL_MESSAGE_SIZE (PCSX_SERIAL_HEADER_SIZE + PCSX_SERIAL_INPUT_SIZE)

enum pcsx_serial_type
{
    PCSX_SERIAL_TYPE_INPUT = 3,
};

/* Buttons replace the held set; the firmware releases them 500 ms after the
   last message. Bits are RetroPad joypad IDs. */
enum pcsx_serial_button
{
    PCSX_SERIAL_B = 1u << 0,
    PCSX_SERIAL_Y = 1u << 1,
    PCSX_SERIAL_SELECT = 1u << 2,
    PCSX_SERIAL_START = 1u << 3,
    PCSX_SERIAL_UP = 1u << 4,
    PCSX_SERIAL_DOWN = 1u << 5,
    PCSX_SERIAL_LEFT = 1u << 6,
    PCSX_SERIAL_RIGHT = 1u << 7,
    PCSX_SERIAL_A = 1u << 8,
    PCSX_SERIAL_X = 1u << 9,
    PCSX_SERIAL_L = 1u << 10,
    PCSX_SERIAL_R = 1u << 11,
    PCSX_SERIAL_L2 = 1u << 12,
    PCSX_SERIAL_R2 = 1u << 13,
    PCSX_SERIAL_L3 = 1u << 14,
    PCSX_SERIAL_R3 = 1u << 15,
};

/* One-shot command: ID in the low byte, argument in the high byte. The
   argument is the slot (0-9, 10 for the auto slot) for save and load and
   zero otherwise. */
enum pcsx_serial_command
{
    PCSX_SERIAL_COMMAND_NONE = 0,
    PCSX_SERIAL_COMMAND_SAVE_STATE = 1,
    PCSX_SERIAL_COMMAND_LOAD_STATE = 2,
    PCSX_SERIAL_COMMAND_STATUS = 3,
    PCSX_SERIAL_COMMAND_HOME = 7,
    PCSX_SERIAL_COMMAND_SCREENSHOT = 8,
    PCSX_SERIAL_COMMAND_STOP = 9,
    PCSX_SERIAL_COMMAND_RESUME = 10,
    PCSX_SERIAL_COMMAND_RESET = 11,
    /* Speaker volume by 3 dB */
    PCSX_SERIAL_COMMAND_VOLUME_DOWN = 12,
    PCSX_SERIAL_COMMAND_VOLUME_UP = 13,
};

#define PCSX_SERIAL_COMMAND_ID(command) ((command) & 0xffu)
#define PCSX_SERIAL_COMMAND_ARG(command) ((command) >> 8)

static inline uint16_t pcsx_serial_read_u16(const uint8_t *data)
{
    return (uint16_t)(data[0] << 8 | data[1]);
}

static inline uint32_t pcsx_serial_read_u32(const uint8_t *data)
{
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 | (uint32_t)data[2] << 8 | data[3];
}

static inline void pcsx_serial_write_u16(uint8_t *data, uint16_t value)
{
    data[0] = value >> 8;
    data[1] = value;
}

static inline void pcsx_serial_write_u32(uint8_t *data, uint32_t value)
{
    data[0] = value >> 24;
    data[1] = value >> 16;
    data[2] = value >> 8;
    data[3] = value;
}

/* Fills a complete INPUT message. */
static inline void pcsx_serial_write_input(uint8_t *data, uint32_t sequence,
        uint64_t timestamp_us, uint16_t buttons, uint16_t command)
{
    pcsx_serial_write_u32(data, PCSX_SERIAL_MAGIC);
    pcsx_serial_write_u16(data + 4, PCSX_SERIAL_VERSION);
    pcsx_serial_write_u16(data + 6, PCSX_SERIAL_TYPE_INPUT);
    pcsx_serial_write_u32(data + 8, PCSX_SERIAL_INPUT_SIZE);
    pcsx_serial_write_u32(data + 12, sequence);
    pcsx_serial_write_u32(data + 16, timestamp_us >> 32);
    pcsx_serial_write_u32(data + 20, (uint32_t)timestamp_us);
    pcsx_serial_write_u16(data + 24, buttons);
    pcsx_serial_write_u16(data + 26, command);
}

#endif
