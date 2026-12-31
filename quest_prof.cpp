// Finds out what is slow on the headset: every 20 s the log gets the CPU share of each thread, the core it runs
// on, the clocks, and the busiest functions (sampled every 4 ms of a thread's own CPU time, with their callers).
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <fstream>
#include <link.h>
#include <map>
#include <sched.h>
#include <set>
#include <signal.h>
#include <string>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <thread>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr int kDepth = 10;
struct Sample {
    int tid, n;
    uintptr_t pc[kDepth];
};
constexpr unsigned kMax = 1u << 16;
Sample sRing[kMax];
std::atomic<unsigned> sCount{0};
std::atomic<bool> sOn{false};
int sPid;

void onProf(int, siginfo_t*, void* ucv) {
    if (!sOn.load(std::memory_order_relaxed)) return;
    const int err = errno;
    const unsigned i = sCount.fetch_add(1, std::memory_order_relaxed);
    if (i < kMax) {
        Sample& s = sRing[i];
        const auto& m = static_cast<ucontext_t*>(ucv)->uc_mcontext;
        s.tid = int(syscall(SYS_gettid));
        s.pc[0] = m.pc;
        s.pc[1] = m.regs[30];
        s.n = 2;
        uintptr_t fp = m.regs[29], low = m.sp;
        while (s.n < kDepth && fp >= low && !(fp & 7)) {
            uintptr_t rec[2];
            iovec l{rec, sizeof(rec)}, r{reinterpret_cast<void*>(fp), sizeof(rec)};
            // Not a plain read: a register that is no frame pointer must not crash the game.
            if (syscall(SYS_process_vm_readv, sPid, &l, 1, &r, 1, 0) != long(sizeof(rec)) || !rec[1]) break;
            if (rec[1] != s.pc[s.n - 1]) s.pc[s.n++] = rec[1];
            low = fp + 16;
            fp = rec[0];
        }
    }
    errno = err;
}

struct Sym {
    uintptr_t at, end;
    std::string name;
};
struct Lib {
    uintptr_t base, lo, hi;
    std::string path;
    bool loaded = false;
    std::vector<Sym> syms;
};
std::vector<Lib> sLibs;
const bool sTables = std::getenv("LQ_PROFILE") != nullptr;  // busiest functions per thread

int addLib(dl_phdr_info* i, size_t, void*) {
    Lib l{i->dlpi_addr, UINTPTR_MAX, 0, i->dlpi_name ? i->dlpi_name : ""};
    for (int k = 0; k < i->dlpi_phnum; k++)
        if (i->dlpi_phdr[k].p_type == PT_LOAD) {
            l.lo = std::min<uintptr_t>(l.lo, l.base + i->dlpi_phdr[k].p_vaddr);
            l.hi = std::max<uintptr_t>(l.hi, l.base + i->dlpi_phdr[k].p_vaddr + i->dlpi_phdr[k].p_memsz);
        }
    for (const Lib& o : sLibs)
        if (o.base == l.base && o.path == l.path) return 0;
    if (l.hi) sLibs.push_back(std::move(l));
    return 0;
}

void loadSyms(Lib& l) {
    l.loaded = true;
    std::ifstream f(l.path, std::ios::binary);
    ElfW(Ehdr) h{};
    if (!f.read(reinterpret_cast<char*>(&h), sizeof(h)) || std::memcmp(h.e_ident, ELFMAG, SELFMAG) || !h.e_shnum) return;
    std::vector<ElfW(Shdr)> sh(h.e_shnum);
    f.seekg(std::streamoff(h.e_shoff));
    if (!f.read(reinterpret_cast<char*>(sh.data()), std::streamsize(sh.size() * sizeof(sh[0])))) return;
    const ElfW(Shdr)* t = nullptr;
    for (const auto& s : sh)
        if (s.sh_type == SHT_SYMTAB || (s.sh_type == SHT_DYNSYM && !t)) t = &s;
    if (!t || t->sh_link >= sh.size()) return;
    std::vector<ElfW(Sym)> sy(t->sh_size / sizeof(ElfW(Sym)));
    std::string str(sh[t->sh_link].sh_size + 1, '\0');
    f.seekg(std::streamoff(t->sh_offset));
    f.read(reinterpret_cast<char*>(sy.data()), std::streamsize(sy.size() * sizeof(sy[0])));
    f.seekg(std::streamoff(sh[t->sh_link].sh_offset));
    if (!f.read(str.data(), std::streamsize(str.size() - 1))) return;
    for (const auto& s : sy)
        if ((s.st_info & 15) == STT_FUNC && s.st_value && s.st_size && s.st_name < str.size())
            l.syms.push_back({s.st_value, s.st_value + s.st_size, str.c_str() + s.st_name});
    std::sort(l.syms.begin(), l.syms.end(), [](const Sym& a, const Sym& b) { return a.at < b.at; });
}

std::string nameOf(uintptr_t pc) {
    for (Lib& l : sLibs) {
        if (pc < l.lo || pc >= l.hi) continue;
        if (!l.loaded) loadSyms(l);
        const uintptr_t v = pc - l.base;
        auto it = std::upper_bound(l.syms.begin(), l.syms.end(), v, [](uintptr_t a, const Sym& s) { return a < s.at; });
        const std::string file = l.path.substr(l.path.rfind('/') + 1);
        if (it != l.syms.begin() && v < (--it)->end) {
            int st = 0;
            char* d = abi::__cxa_demangle(it->name.c_str(), nullptr, nullptr, &st);
            std::string n = d ? d : it->name;
            std::free(d);
            return n.substr(0, 110) + (file == "libmain.so" ? "" : " [" + file + "]");
        }
        char b[40];
        std::snprintf(b, sizeof(b), "+0x%zx", size_t(v & ~uintptr_t(0xff)));
        return file + b;
    }
    return "?";
}

std::string line(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

struct Task {
    std::string name;
    uint64_t ticks = 0;
    int cpu = -1;
};
std::map<int, Task> tasks() {
    std::map<int, Task> out;
    DIR* d = opendir("/proc/self/task");
    if (!d) return out;
    while (const dirent* e = readdir(d)) {
        const int tid = std::atoi(e->d_name);
        if (tid <= 0) continue;
        const std::string s = line(std::string("/proc/self/task/") + e->d_name + "/stat");
        const size_t a = s.find('('), b = s.rfind(')');
        if (a == std::string::npos || b == std::string::npos) continue;
        Task t;
        t.name = s.substr(a + 1, b - a - 1);
        // After the name: field 3 (state); 14 utime, 15 stime, 39 processor.
        size_t p = b + 2;
        for (int f = 3; f <= 39 && p < s.size(); f++) {
            if (f == 14 || f == 15) t.ticks += std::strtoull(s.c_str() + p, nullptr, 10);
            if (f == 39) t.cpu = std::atoi(s.c_str() + p);
            p = s.find(' ', p);
            if (p == std::string::npos) break;
            p++;
        }
        out[tid] = t;
    }
    closedir(d);
    return out;
}

void printTop(const char* what, const std::map<std::string, int>& m, int total, size_t count) {
    std::vector<std::pair<int, std::string>> v;
    for (const auto& [n, c] : m) v.push_back({c, n});
    std::sort(v.rbegin(), v.rend());
    std::printf("[prof]   %s:\n", what);
    for (size_t i = 0; i < v.size() && i < count && v[i].first * 100 >= total; i++)
        std::printf("[prof]     %5.1f%% %s\n", 100.0 * v[i].first / total, v[i].second.c_str());
}

// What the app's memory consists of. The list by name (it reads every mapping, some ms) only when the total is
// high, and at most once a minute.
void memory() {
    static int sWait = 0;
    long rss = 0, anon = 0, file = 0, shm = 0, swap = 0;
    char l[512];
    if (FILE* f = std::fopen("/proc/self/status", "r")) {
        while (std::fgets(l, sizeof(l), f)) {
            std::sscanf(l, "VmRSS: %ld", &rss);
            std::sscanf(l, "RssAnon: %ld", &anon);
            std::sscanf(l, "RssFile: %ld", &file);
            std::sscanf(l, "RssShmem: %ld", &shm);
            std::sscanf(l, "VmSwap: %ld", &swap);
        }
        std::fclose(f);
    }
    std::printf("[prof] memory %ld MB: own %ld, files %ld, shared %ld, swapped out %ld\n", rss / 1024, anon / 1024, file / 1024,
                shm / 1024, swap / 1024);
    if (sWait > 0) sWait--;
    if (rss < 1800L * 1024 || sWait > 0) return;
    sWait = 3;
    std::map<std::string, std::pair<long, int>> by;
    if (FILE* f = std::fopen("/proc/self/smaps", "r")) {
        std::string name;
        while (std::fgets(l, sizeof(l), f)) {
            unsigned long a, b;
            char perm[8];
            int at = 0;
            long kb;
            if (std::sscanf(l, "%lx-%lx %7s %*s %*s %*s %n", &a, &b, perm, &at) == 3 && at > 0) {
                name = l + at;
                while (!name.empty() && (name.back() == '\n' || name.back() == ' ')) name.pop_back();
                if (name.empty()) name = "(no name)";
            } else if (std::sscanf(l, "Rss: %ld", &kb) == 1) {
                by[name].first += kb;
                by[name].second++;
            }
        }
        std::fclose(f);
    }
    std::vector<std::pair<long, std::string>> top;
    for (const auto& [n, v] : by) top.push_back({v.first, n + " (" + std::to_string(v.second) + " pieces)"});
    std::sort(top.rbegin(), top.rend());
    for (size_t i = 0; i < top.size() && i < 8; i++) std::printf("[prof]   %ld MB %s\n", top[i].first / 1024, top[i].second.c_str());
}

void run() {
    const int cpus = int(sysconf(_SC_NPROCESSORS_CONF));
    cpu_set_t set;
    CPU_ZERO(&set);
    sched_getaffinity(0, sizeof(set), &set);
    std::string can;
    for (int c = 0; c < cpus; c++)
        if (CPU_ISSET(c, &set)) can += " " + std::to_string(c);
    std::printf("[prof] %d cores, this app may use:%s\n", cpus, can.c_str());
    for (int c = 0; c < cpus; c++) {
        const std::string r = "/sys/devices/system/cpu/cpu" + std::to_string(c);
        std::string s;
        for (int i = 0; i < 5; i++) {
            const std::string k = r + "/cache/index" + std::to_string(i), lv = line(k + "/level");
            if (!lv.empty()) s += " L" + lv + " " + line(k + "/type") + " shared by " + line(k + "/shared_cpu_list") + ";";
        }
        std::printf("[prof] core %d: max %s kHz, capacity %s, caches:%s\n", c, line(r + "/cpufreq/cpuinfo_max_freq").c_str(),
                    line(r + "/cpu_capacity").c_str(), s.empty() ? " (not readable)" : s.c_str());
    }
    std::map<int, timer_t> timers;
    std::set<int> failed;
    auto before = tasks();
    constexpr int kSecs = 20;
    const double hz = double(sysconf(_SC_CLK_TCK));
    for (;;) {
        sCount = 0;
        sOn = true;
        std::map<int, std::map<int, int>> where;  // tid -> core -> sightings
        for (int i = 0; i < kSecs; i++) {
            sleep(1);
            for (const auto& [tid, t] : tasks()) where[tid][t.cpu]++;
        }
        sOn = false;
        usleep(20000);
        const auto now = tasks();
        std::vector<std::pair<double, int>> busy;
        double all = 0;
        for (const auto& [tid, t] : now) {
            const auto o = before.find(tid);
            const double pct = 100.0 * double(t.ticks - (o == before.end() ? 0 : o->second.ticks)) / hz / kSecs;
            all += pct;
            busy.push_back({pct, tid});
        }
        std::sort(busy.rbegin(), busy.rend());
        std::string clocks;
        for (int c = 0; c < cpus; c++) {
            const std::string f = line("/sys/devices/system/cpu/cpu" + std::to_string(c) + "/cpufreq/scaling_cur_freq");
            clocks += " " + (f.empty() ? std::string("?") : std::to_string(std::atoi(f.c_str()) / 1000));
        }
        const std::string gb = line("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage"), gc = line("/sys/class/kgsl/kgsl-3d0/clock_mhz");
        std::printf("[prof] ==== last %d s: %.0f%% of one core in all; clocks MHz:%s; GPU busy %s, MHz %s\n", kSecs, all, clocks.c_str(),
                    gb.empty() ? "?" : gb.c_str(), gc.empty() ? "?" : gc.c_str());
        memory();
        dl_iterate_phdr(addLib, nullptr);
        const unsigned n = std::min(sCount.load(), kMax);
        for (size_t i = 0; i < busy.size() && i < 4 && busy[i].first >= 1.0; i++) {
            const auto [pct, tid] = busy[i];
            std::string on;
            for (const auto& [c, k] : where[tid]) on += " " + std::to_string(c) + "(" + std::to_string(k) + ")";
            std::printf("[prof] thread %d (%s): %.0f%% busy, seen on cores%s\n", tid, now.at(tid).name.c_str(), pct, on.c_str());
            if (!sTables || i >= 6 || pct < 5) continue;
            std::map<std::string, int> self, incl;
            std::map<uintptr_t, std::string> names;
            int total = 0;
            for (unsigned k = 0; k < n; k++) {
                const Sample& s = sRing[k];
                if (s.tid != tid) continue;
                total++;
                std::set<std::string> seen;
                for (int d = 0; d < s.n; d++) {
                    const uintptr_t a = d ? s.pc[d] - 4 : s.pc[d];  // inside the call, not after it
                    auto it = names.find(a);
                    if (it == names.end()) it = names.emplace(a, nameOf(a)).first;
                    if (d == 0) self[it->second]++;
                    seen.insert(it->second);
                }
                for (const auto& x : seen) incl[x]++;
            }
            if (total < 20) continue;
            printTop("in the function itself", self, total, 14);
            printTop("including what it calls", incl, total, 26);
        }
        // Sampling timers for the threads that turned out to be busy (from the next report on).
        for (auto it = timers.begin(); it != timers.end();) {
            if (now.count(it->first)) { ++it; continue; }
            timer_delete(it->second);
            it = timers.erase(it);
        }
        const int self = int(syscall(SYS_gettid));
        for (size_t i = 0; sTables && i < busy.size() && i < 12 && busy[i].first >= 2.0; i++) {
            const int tid = busy[i].second;
            if (tid == self || timers.count(tid) || failed.count(tid)) continue;
            sigevent ev{};
            ev.sigev_notify = SIGEV_THREAD_ID;
            ev.sigev_signo = SIGPROF;
#ifdef __ANDROID__
            ev.sigev_notify_thread_id = tid;
#else
            ev._sigev_un._tid = tid;
#endif
            timer_t t;
            const clockid_t clk = clockid_t((~unsigned(tid) << 3) | 6);  // that thread's CPU time
            if (timer_create(clk, &ev, &t) != 0) {
                std::printf("[prof] no sampling of thread %d: %s\n", tid, std::strerror(errno));
                failed.insert(tid);
                continue;
            }
            itimerspec ts{{0, 4000000}, {0, 4000000}};
            timer_settime(t, 0, &ts, nullptr);
            timers[tid] = t;
        }
        before = tasks();
    }
}
}  // namespace

void questProfile() {
    sPid = getpid();
    struct sigaction sa{};
    sa.sa_sigaction = onProf;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, nullptr) != 0) return;
    std::thread(run).detach();
}
