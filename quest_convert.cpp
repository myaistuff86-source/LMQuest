// The game code, made on the headset (quest_convert.h). The compiler is Zig's program (it holds clang and lld, and needs nothing
// of the system), packed into the app as if it were a library: only from there does Android let an app start programs.
#include "quest_convert.h"

#include "recompiler/recompiler.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

extern char** environ;
extern "C" const char lqSymbols[], lqSymbolsEnd[], lqSplits[], lqSplitsEnd[], lqHooks[], lqHooksEnd[], lqModuleRt[], lqModuleRtEnd[], lqCtx[], lqCtxEnd[], lqAbi[],
    lqAbiEnd[];

namespace {
namespace fs = std::filesystem;
// As on the PC (step 1 of the conversion): the same code comes out.
const std::vector<std::string> kCompile = {
    "clang", "--target=aarch64-linux-android29", "-std=c++20", "-fPIC", "-fvisibility=hidden", "-ffreestanding", "-nostdinc", "-fno-exceptions", "-fno-rtti",
    "-fno-threadsafe-statics", "-fno-math-errno", "-fno-stack-protector", "-ffp-contract=off", "-funwind-tables", "-mno-outline-atomics", "-Wno-unused-label",
    "-Wno-unused-variable", "-O2"};
const std::vector<std::string> kLink = {"ld.lld", "-m", "aarch64linux", "-shared", "-nostdlib", "--eh-frame-hdr", "-Bsymbolic", "-z", "defs", "-z", "noexecstack", "-z", "now",
                                        "-z", "max-page-size=16384", "-O1", "--hash-style=both", "-soname", "lm_game_module.so"};
constexpr const char* kVersion = "quest code 1, zig 0.17.1";
constexpr int kJobs = 3;  // the cores an app may use

fs::path compiler() {
    Dl_info me{};
    if (!dladdr(reinterpret_cast<const void*>(&questCanConvert), &me) || !me.dli_fname) return {};
    return fs::path(me.dli_fname).parent_path() / "libcompiler.so";
}
std::string text(const fs::path& p, size_t most = std::string::npos) {
    std::ifstream in(p, std::ios::binary);
    std::string s{std::istreambuf_iterator<char>(in), {}};
    return s.substr(0, most);
}
bool write(const fs::path& p, std::string_view s) {
    std::ofstream out(p, std::ios::binary);
    out.write(s.data(), std::streamsize(s.size()));
    out.close();
    return bool(out);
}
// Runs the compiler; false with what it said.
bool run(const fs::path& exe, const std::vector<std::string>& args, const fs::path& said, const std::atomic<bool>& stop, long& memory, std::string& error) {
    std::vector<char*> argv{const_cast<char*>(exe.c_str())};
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, said.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    pid_t pid = 0;
    const int err = posix_spawn(&pid, exe.c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (err) {
        error = "The compiler could not be started (" + std::to_string(err) + ")";
        return false;
    }
    setpriority(PRIO_PROCESS, id_t(pid), 5);  // the headset's picture comes first
    int status = 0;
    rusage used{};
    for (;;) {
        const pid_t r = wait4(pid, &status, WNOHANG, &used);
        if (r == pid) break;
        if (r < 0 && errno != EINTR) {
            error = "The compiler was lost";
            return false;
        }
        if (stop) kill(pid, SIGKILL);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    memory = used.ru_maxrss / 1024;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
    if (stop) error = "Stopped";
    else error = (WIFSIGNALED(status) ? "The compiler was ended by signal " + std::to_string(WTERMSIG(status)) : "The compiler gave up (" + std::to_string(WEXITSTATUS(status)) + ")") +
                 ": " + text(said, 1500);
    return false;
}
}  // namespace

bool questCanConvert() {
    std::error_code ec;
    return fs::is_regular_file(compiler(), ec);
}
std::string questConvertKey(const setup::Disc& disc) { return std::string(kVersion) + " " + disc.dolSha1(); }

bool questConvert(const setup::Disc& disc, const fs::path& dir, const std::function<void(const std::string&, float)>& report, const std::atomic<bool>& stop, std::string& error) {
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
    const auto start = Clock::now();
    const fs::path exe = compiler(), work = dir / "convert";
    const std::string key = questConvertKey(disc);
    std::error_code ec;
    if (text(work / "key") != key) fs::remove_all(work, ec);  // else what is there already is used
    fs::create_directories(work / "src", ec);
    fs::create_directories(work / "obj", ec);
    fs::create_directories(work / "include" / "recomp", ec);
    if (const auto room = fs::space(work, ec); !ec && room.available < 600ull << 20) {
        error = "The headset needs 600 MB of free space for this";
        return false;
    }
    if (!write(work / "key", key)) {
        error = "Could not write to the app's folder";
        return false;
    }
    setenv("HOME", work.c_str(), 1), setenv("TMPDIR", work.c_str(), 1);

    report("Reading the game code", 0);
    std::vector<std::string> names;
    {
        lmrc::Input in;
        in.dol = disc.dol();
        in.version = "GLME01";
        in.symbols.assign(lqSymbols, lqSymbolsEnd);
        in.splits.assign(lqSplits, lqSplitsEnd);
        in.hooks.assign(lqHooks, lqHooksEnd);
        lmrc::Output out;
        if (!lmrc::recompile(in, out, error)) return false;
        for (const auto& [name, code] : out.files) {
            if (!write(work / "src" / name, code)) {
                error = "Could not write to the app's folder";
                return false;
            }
            if (name.ends_with(".cpp")) names.push_back(name);
        }
        std::printf("[convert] %s; %.1f s\n", out.summary.c_str(), since(start));
    }
    if (!write(work / "include/recomp/ctx.h", {lqCtx, size_t(lqCtxEnd - lqCtx)}) || !write(work / "include/recomp/module_abi.h", {lqAbi, size_t(lqAbiEnd - lqAbi)}) ||
        !write(work / "src/module_rt.cpp", {lqModuleRt, size_t(lqModuleRtEnd - lqModuleRt)})) {
        error = "Could not write to the app's folder";
        return false;
    }
    names.push_back("module_rt.cpp");
    const auto size = [&](const std::string& n) {
        std::error_code e;
        return fs::file_size(work / "src" / n, e);
    };
    std::sort(names.begin(), names.end(), [&](const auto& a, const auto& b) { return size(a) > size(b); });
    const auto object = [&](const std::string& n) { return work / "obj" / (fs::path(n).stem().string() + ".o"); };

    std::mutex m;
    size_t next = 0, done = 0;
    long most = 0;
    std::uintmax_t all = 0, ready = 0;
    for (const auto& n : names) all += size(n);
    std::string failure;
    report("Making it", 0.02f);
    const auto worker = [&] {
        for (;;) {
            std::string n;
            {
                std::lock_guard lk(m);
                if (next >= names.size() || !failure.empty() || stop) return;
                n = names[next++];
            }
            const auto began = Clock::now();
            const fs::path to = object(n), half = work / "obj" / (n + ".half");
            std::error_code e;
            const bool there = fs::is_regular_file(to, e);
            long memory = 0;
            std::string why;
            bool good = there;
            if (!there) {
                auto args = kCompile;
                for (const std::string& a : {"-I" + (work / "include").string(), std::string("-c"), (work / "src" / n).string(), std::string("-o"), half.string()}) args.push_back(a);
                good = run(exe, args, work / "obj" / (n + ".log"), stop, memory, why);
                if (good) {
                    fs::rename(half, to, e);
                    if (e) good = false, why = e.message();
                }
            }
            std::lock_guard lk(m);
            if (!good) {
                if (failure.empty()) failure = n + ": " + why;
                return;
            }
            done++, ready += size(n), most = std::max(most, memory);
            std::printf("[convert] %zu of %zu: %s, %.0f KB, %s%.1f s, %ld MB\n", done, names.size(), n.c_str(), double(size(n)) / 1024, there ? "from before, " : "", since(began), memory);
            std::fflush(stdout);
            report("Making it (" + std::to_string(done) + " of " + std::to_string(names.size()) + ")", 0.02f + 0.94f * float(double(ready) / double(std::max<std::uintmax_t>(all, 1))));
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < kJobs; i++) threads.emplace_back(worker);
    for (auto& t : threads) t.join();
    if (failure.empty() && stop) failure = "Stopped";
    if (!failure.empty()) {
        error = failure;
        return false;
    }

    report("Putting it together", 0.97f);
    auto args = kLink;
    args.push_back("-o"), args.push_back((work / "made.so").string());
    for (const auto& n : names) args.push_back(object(n).string());
    long memory = 0;
    if (!run(exe, args, work / "link.log", stop, memory, error)) return false;
    fs::remove(dir / "made.key", ec);
    ec.clear();
    fs::rename(work / "made.so", dir / "made.so", ec);
    if (ec || !write(dir / "made.key", key)) {
        error = "Could not keep the game code: " + ec.message();
        return false;
    }
    std::printf("[convert] done in %.0f s: %.1f MB; at most %ld MB of memory for each of %d\n", since(start), double(fs::file_size(dir / "made.so", ec)) / 1048576, most, kJobs);
    fs::remove_all(work, ec);
    return true;
}
