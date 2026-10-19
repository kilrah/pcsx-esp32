/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "serial.h"

#include <stdio.h>

#ifdef _WIN32

int serial_open(const char *path, unsigned baud)
{
    (void)path;
    (void)baud;
    fprintf(stderr, "Serial input is not supported on Windows yet\n");
    return -1;
}

void serial_reset(int port)
{
    (void)port;
}

int serial_read(int port, void *data, size_t size)
{
    (void)port;
    (void)data;
    (void)size;
    return -1;
}

int serial_write(int port, const void *data, size_t size)
{
    (void)port;
    (void)data;
    (void)size;
    return -1;
}

void serial_close(int port)
{
    (void)port;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <IOKit/serial/ioss.h>
#endif

static void serial_lines(int port, int set_bits, int clear_bits)
{
    if (set_bits)
        ioctl(port, TIOCMBIS, &set_bits);
    if (clear_bits)
        ioctl(port, TIOCMBIC, &clear_bits);
}

static speed_t serial_speed(unsigned baud)
{
    switch (baud)
    {
    case 115200: return B115200;
    case 230400: return B230400;
#ifdef B2000000
    case 2000000: return B2000000;
#endif
    default: return 0;
    }
}

int serial_open(const char *path, unsigned baud)
{
    struct termios options;
    speed_t speed = serial_speed(baud);
    int port = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (port < 0)
    {
        perror(path);
        return -1;
    }
    if (tcgetattr(port, &options) != 0)
    {
        perror(path);
        close(port);
        return -1;
    }
    cfmakeraw(&options);
    cfsetispeed(&options, speed ? speed : B115200);
    cfsetospeed(&options, speed ? speed : B115200);
    options.c_cflag |= CLOCAL | CREAD;
    options.c_cflag &= ~(CSTOPB | CRTSCTS | HUPCL);
    options.c_cc[VMIN] = 0;
    options.c_cc[VTIME] = 0;
    if (tcsetattr(port, TCSANOW, &options) != 0)
    {
        perror(path);
        close(port);
        return -1;
    }
    if (!speed)
    {
#ifdef __APPLE__
        speed_t custom = baud;

        if (ioctl(port, IOSSIOSPEED, &custom) != 0)
#endif
        {
            fprintf(stderr, "%s: unsupported baud rate %u\n", path, baud);
            close(port);
            return -1;
        }
    }
    /* Both lines in one call: changing either alone resets the board. */
    serial_lines(port, 0, TIOCM_DTR | TIOCM_RTS);
    tcflush(port, TCIOFLUSH);
    return port;
}

void serial_reset(int port)
{
    const struct timespec pulse = {0, 200 * 1000 * 1000};

    /* DTR released keeps IO0 high, so the board boots the app. */
    serial_lines(port, TIOCM_RTS, TIOCM_DTR);
    nanosleep(&pulse, NULL);
    serial_lines(port, 0, TIOCM_RTS);
}

int serial_read(int port, void *data, size_t size)
{
    ssize_t count = read(port, data, size);

    if (count < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    return (int)count;
}

int serial_write(int port, const void *data, size_t size)
{
    ssize_t count = write(port, data, size);

    if (count < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    return (int)count;
}

void serial_close(int port)
{
    if (port >= 0)
        close(port);
}

#endif
