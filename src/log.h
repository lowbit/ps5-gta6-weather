/* The payload's log file, shared by the weather modules. */
#pragma once

#define LOG_DIR "/data/gta6weather"
#define LOG_PATH LOG_DIR "/log.txt"

void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
