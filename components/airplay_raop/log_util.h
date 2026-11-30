// esphome-airplay: replaces squeezelite's log_util.h and routes the RAOP logs to ESPHome's logger.
// Not part of the vendored code; GPLv3 like the rest of this repository.

#pragma once

typedef enum { lERROR = 0, lWARN, lINFO, lDEBUG, lSDEBUG } log_level;

#ifdef __cplusplus
extern "C" {
#endif

void raop_log(log_level level, int line, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

#ifdef __cplusplus
}
#endif

#define LOG_ERROR(fmt, ...) raop_log(lERROR, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) if (*loglevel >= lWARN) raop_log(lWARN, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...) if (*loglevel >= lINFO) raop_log(lINFO, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_DEBUG(fmt, ...) if (*loglevel >= lDEBUG) raop_log(lDEBUG, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_SDEBUG(fmt, ...) if (*loglevel >= lSDEBUG) raop_log(lSDEBUG, __LINE__, fmt, ##__VA_ARGS__)
