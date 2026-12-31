// Entry point on the Quest: SDL's Java side calls SDL_main. Sets the folders and the log up, then runs
// the port's own main (renamed aurora_main by aurora/main.h).
#include <aurora/main.h>
#undef main
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_system.h>

#include "quest_xr.h"

#include <android/log.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>

void questProfile();     // quest_prof.cpp
void questInputStart();  // quest_input.cpp

namespace {
// stdout and stderr go to logcat (tag LMQuest) and to files/log.txt.
void startLog(const std::string& file) {
    static int fds[2];
    if (pipe(fds) != 0) return;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    FILE* out = std::fopen(file.c_str(), "w");
    std::thread([out] {
        std::string line;
        char buf[1024];
        for (ssize_t n; (n = read(fds[0], buf, sizeof(buf))) > 0;) {
            if (out) {
                std::fwrite(buf, 1, size_t(n), out);
                std::fflush(out);
            }
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == '\n' || line.size() > 900) {
                    __android_log_write(ANDROID_LOG_INFO, "LMQuest", line.c_str());
                    line.clear();
                }
                if (buf[i] != '\n') line += buf[i];
            }
        }
    }).detach();
}
}  // namespace

int main(int argc, char* argv[]) {
    const char* ext = SDL_GetAndroidExternalStoragePath();
    const char* in = SDL_GetAndroidInternalStoragePath();
    if (!ext || !in) return 1;
    setenv("LQ_EXTERNAL", ext, 1);  // game.iso, module.so, saves
    setenv("LQ_INTERNAL", in, 1);   // pipelines.bin, the module's loadable copy, shader caches
    setenv("HOME", ext, 1);
    setenv("XDG_CONFIG_HOME", ext, 1);
    setenv("XDG_DATA_HOME", ext, 1);
    setenv("XDG_CACHE_HOME", in, 1);
    setenv("LM_PORTABLE", "0", 1);
    setenv("LM_UPDATE_CHECK", "0", 1);  // never replaced by a PC release
    setenv("LM_PRESENT_TIMING", "1", 1);  // [perf]: CPU and GPU time per frame, every 10 s
    setenv("LM_PERF_LOG", "10", 1);
    // The PC port's exact GameCube effects (whole-screen passes, every alpha-tested draw twice, integer
    // colour maths) are what a headset's tile-based graphics chip does worst.
    setenv("LM_ACCURACY", "0", 0);
    setenv("LM_PIPELINE_THREADS", "5", 0);
    startLog(std::string(ext) + "/log.txt");
    std::printf("[quest] LMQuest 0.72\n");
    questProfile();
    if (!questXrStart()) questInputStart();  // the headset, else the flat window's pointer
    return aurora_main(argc, argv);
}
