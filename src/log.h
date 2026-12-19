// stream — tiny printf-style logging to stderr.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdio.h>

extern bool g_verbose;

#define STREAM_LOG(level, ...)                         \
    do {                                               \
        fprintf(stderr, "stream: " level __VA_ARGS__); \
        fputc('\n', stderr);                           \
    } while (0)

#define log_error(...) STREAM_LOG("error: ", __VA_ARGS__)
#define log_warn(...)  STREAM_LOG("warning: ", __VA_ARGS__)
#define log_info(...)  STREAM_LOG("", __VA_ARGS__)
#define log_debug(...)                                 \
    do {                                               \
        if (g_verbose)                                 \
            STREAM_LOG("debug: ", __VA_ARGS__);        \
    } while (0)
