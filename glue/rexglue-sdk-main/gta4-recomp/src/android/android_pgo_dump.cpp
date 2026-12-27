// Profile-guided optimization, recording build only (LIBERTY_ANDROID_PGO=generate).
// Android never runs atexit for an app process, so the counters are written
// from a background thread every minute. The profile runtime appends to an
// existing file, so each snapshot of the cumulative counters goes to a new .tmp
// file that then replaces the .profraw. Pull the .profraw files from the
// app's files/pgo directory and merge them with llvm-profdata.
#if defined(LIBERTY_PGO_GENERATE)

#include <android/log.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <thread>

extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);

namespace {

struct PgoDumper {
  PgoDumper() {
    constexpr const char* kDirectory = "/data/data/com.libertyrecomp/files/pgo";
    mkdir(kDirectory, 0700);
    // The runtime keeps the pointer, so the name has static storage.
    static char temporary[128], finished[128];
    std::snprintf(temporary, sizeof(temporary), "%s/libmain-%d.tmp", kDirectory, getpid());
    std::snprintf(finished, sizeof(finished), "%s/libmain-%d.profraw", kDirectory, getpid());
    __llvm_profile_set_filename(temporary);
    std::thread([] {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        std::remove(temporary);
        int result = __llvm_profile_write_file();
        if (result == 0) result = std::rename(temporary, finished);
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "pgo: profile written (%d)", result);
      }
    }).detach();
  }
};

PgoDumper pgo_dumper;

}  // namespace

#endif
