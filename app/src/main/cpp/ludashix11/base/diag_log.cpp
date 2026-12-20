#include "base/diag_log.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace {
std::mutex g_mutex;
std::FILE* g_file = nullptr;
}

namespace ludashi::diag {

void SetLogFile(const char* path) {
    std::lock_guard lock(g_mutex);
    if (g_file) { std::fclose(g_file); g_file = nullptr; }
    if (path && *path) {
        g_file = std::fopen(path, "a");
        if (g_file) {
            std::setvbuf(g_file, nullptr, _IOLBF, 0);
            std::fprintf(g_file, "=== native diag log attached ===\n");
            std::fflush(g_file);
        }
    }
}

void Write(const char* priority, const char* fmt, ...) {
    char message[2048];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
#ifdef __ANDROID__
    int prio = (priority && priority[0] == 'E') ? ANDROID_LOG_ERROR :
               (priority && priority[0] == 'W') ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
    __android_log_print(prio, "LudashiX11", "%s", message);
#endif
    std::lock_guard lock(g_mutex);
    if (g_file) {
        std::fprintf(g_file, "%s/%s: LudashiX11: %s\n",
                     priority ? priority : "I", "native", message);
        std::fflush(g_file);
    }
}

}
