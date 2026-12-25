#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib, "onecore.lib")
#pragma comment(lib, "psapi.lib")
using Clock = std::chrono::steady_clock;
using u64 = unsigned long long;
static constexpr u64 KiB = 1024, MiB = KiB * 1024, GiB = MiB * 1024;
static double Us(Clock::time_point a) { return std::chrono::duration<double, std::micro>(Clock::now() - a).count(); }
struct Commit { u64 used, limit, peak; };
static Commit SystemCommit() {
    PERFORMANCE_INFORMATION p{}; p.cb = sizeof(p); GetPerformanceInfo(&p, sizeof(p));
    return {u64(p.CommitTotal) * p.PageSize / MiB, u64(p.CommitLimit) * p.PageSize / MiB, u64(p.CommitPeak) * p.PageSize / MiB};
}
static void Say(const char* what) { auto c = SystemCommit(); printf("  [commit %llu of %llu MiB] %s\n", c.used, c.limit, what); fflush(stdout); }
static constexpr u64 Size = 14 * GiB;
struct Section {
    HANDLE handle{}; char* base{}; DWORD error{};
    explicit Section(DWORD flags, u64 size = Size) {
        handle = CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_WRITE | FILE_MAP_READ, PAGE_READWRITE, flags, size, nullptr, nullptr, 0);
        if (!handle) { error = GetLastError(); return; }
        base = (char*)MapViewOfFile3(handle, GetCurrentProcess(), nullptr, 0, size, 0, PAGE_READWRITE, nullptr, 0);
        if (!base) error = GetLastError();
    }
    ~Section() { if (base) UnmapViewOfFile(base); if (handle) CloseHandle(handle); }
};
static char* g_begin; static u64 g_size; static std::atomic<u64> g_faults;
static LONG WINAPI Handler(PEXCEPTION_POINTERS info) {
    auto* r = info->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    char* a = (char*)r->ExceptionInformation[1];
    if (a < g_begin || a >= g_begin + g_size) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION m{}; VirtualQuery(a, &m, sizeof(m));
    if (m.State == MEM_COMMIT) return EXCEPTION_CONTINUE_EXECUTION;
    char* g = g_begin + ((a - g_begin) & ~(64 * KiB - 1));
    if (!VirtualAlloc(g, 64 * KiB, MEM_COMMIT, PAGE_READWRITE)) return EXCEPTION_CONTINUE_SEARCH;
    ++g_faults; return EXCEPTION_CONTINUE_EXECUTION;
}
static double Touch(char* p, u64 size, std::vector<float>* each = nullptr) {
    auto start = Clock::now();
    for (u64 o = 0; o < size; o += 4096) {
        if (each) { auto t = Clock::now(); *(volatile char*)(p + o) = 1; each->push_back(float(Us(t))); }
        else *(volatile char*)(p + o) = 1;
    }
    return Us(start) / double(size / 4096);
}
static void Costs() {
    puts("== cost of creating the section");
    for (int i = 0; i < 3; ++i) {
        { auto t = Clock::now(); Section s{SEC_COMMIT}; printf("  SEC_COMMIT 14 GiB: %.0f us, %s, error %lu\n", Us(t), s.base ? "ok" : "failed", s.error); if (!i) Say("with SEC_COMMIT"); }
        { auto t = Clock::now(); Section s{SEC_RESERVE}; printf("  SEC_RESERVE 14 GiB: %.0f us, %s, error %lu\n", Us(t), s.base ? "ok" : "failed", s.error); if (!i) Say("with SEC_RESERVE"); }
    }
    puts("== cost of one commit call by size (fresh pages)");
    for (u64 size : {64 * KiB, 2 * MiB, 32 * MiB, 512 * MiB, 1 * GiB, 4 * GiB}) {
        Section s{SEC_RESERVE}; std::vector<double> v;
        const int n = int(std::min<u64>(64, 8 * GiB / size)); bool failed = false;
        for (int i = 0; i < n; ++i) { auto t = Clock::now(); if (!VirtualAlloc(s.base + i * size, size, MEM_COMMIT, PAGE_READWRITE)) { printf("  commit of %llu KiB failed, error %lu\n", size / KiB, GetLastError()); failed = true; break; } v.push_back(Us(t)); }
        if (v.empty()) continue; std::sort(v.begin(), v.end());
        printf("  %8llu KiB: median %.1f us, worst %.1f us, %zu calls%s\n", size / KiB, v[v.size() / 2], v.back(), v.size(), failed ? " (then failed)" : "");
    }
    puts("== first touch of 1 GiB, us per 4 KiB page");
    for (int i = 0; i < 3; ++i) {
        { Section s{SEC_COMMIT, 4 * GiB}; if (s.base) printf("  SEC_COMMIT section: %.3f\n", Touch(s.base, GiB)); }
        { Section s{SEC_RESERVE, 4 * GiB}; VirtualAlloc(s.base, GiB, MEM_COMMIT, PAGE_READWRITE); printf("  reserved, committed in one call: %.3f\n", Touch(s.base, GiB)); }
        { Section s{SEC_RESERVE, 4 * GiB}; auto t = Clock::now(); for (u64 o = 0; o < GiB; o += 64 * KiB) VirtualAlloc(s.base + o, 64 * KiB, MEM_COMMIT, PAGE_READWRITE); double c = Us(t) / double(GiB / 4096); printf("  reserved, committed 64 KiB at a time: %.3f, and %.3f for the commits\n", Touch(s.base, GiB), c); }
        { Section s{SEC_RESERVE, 4 * GiB}; g_begin = s.base; g_size = 4 * GiB; g_faults = 0; void* h = AddVectoredExceptionHandler(1, Handler); double c = Touch(s.base, GiB); RemoveVectoredExceptionHandler(h); g_begin = nullptr; g_size = 0; printf("  reserved, committed by the fault handler: %.3f, %llu faults\n", c, g_faults.load()); }
    }
    puts("== another thread touches committed pages while one commits 4 GiB");
    for (bool commit : {false, true}) {
        Section s{SEC_RESERVE}; VirtualAlloc(s.base, 2 * GiB, MEM_COMMIT, PAGE_READWRITE);
        std::vector<float> each; each.reserve(600000); std::atomic<bool> go{};
        std::thread t([&] { go = true; Touch(s.base, 2 * GiB, &each); });
        while (!go) {} Sleep(20); double took = 0;
        if (commit) { auto c = Clock::now(); if (!VirtualAlloc(s.base + 4 * GiB, 4 * GiB, MEM_COMMIT, PAGE_READWRITE)) printf("  failed %lu\n", GetLastError()); took = Us(c); }
        t.join(); std::sort(each.begin(), each.end());
        printf("  %s: median %.2f us, 99.9%% %.1f us, worst %.1f us; the commit took %.0f us\n", commit ? "with the commit" : "without", each[each.size() / 2], each[each.size() * 999 / 1000], each.back(), took);
    }
}
static std::vector<void*> g_hog;
static void Hog(u64 leave) {
    for (u64 step : {512 * MiB, 64 * MiB, 4 * MiB}) for (;;) { void* p = VirtualAlloc(nullptr, step, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (!p) break; g_hog.push_back(p); }
    Say("filled with private commit until Windows refused");
    u64 freed = 0; while (freed < leave && !g_hog.empty()) { MEMORY_BASIC_INFORMATION m{}; VirtualQuery(g_hog.back(), &m, sizeof(m)); VirtualFree(g_hog.back(), 0, MEM_RELEASE); g_hog.pop_back(); freed += m.RegionSize; }
    Say("after giving some back");
}
static void Release() { for (void* p : g_hog) VirtualFree(p, 0, MEM_RELEASE); g_hog.clear(); }
// Fills the commit up to the CURRENT limit (without letting it grow), then asks for more.
static void Growth(const char* kind) {
    auto c = SystemCommit(); printf("== does the page file grow for: %s\n", kind); Say("before");
    const u64 keep = 512; if (c.limit > c.used + keep) { void* p = VirtualAlloc(nullptr, (c.limit - c.used - keep) * MiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (p) g_hog.push_back(p); }
    Say("512 MiB left");
    std::string k = kind; Section* s = nullptr; if (k != "private" && k != "SEC_COMMIT") s = new Section{SEC_RESERVE};
    for (int i = 0; i < 6; ++i) {
        auto t = Clock::now(); bool ok; DWORD e = 0; Section* one = nullptr;
        if (k == "private") { void* p = VirtualAlloc(nullptr, GiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); ok = p; if (!ok) e = GetLastError(); else g_hog.push_back(p); }
        else if (k == "SEC_COMMIT") { one = new Section{SEC_COMMIT, GiB}; ok = one->base; e = one->error; }
        else { ok = VirtualAlloc(s->base + i * GiB, GiB, MEM_COMMIT, PAGE_READWRITE); if (!ok) e = GetLastError(); }
        double us = Us(t); auto n = SystemCommit(); printf("  1 GiB no. %d: %s, error %lu, %.0f us, limit now %llu MiB, used %llu\n", i + 1, ok ? "ok" : "FAILED", ok ? 0 : e, us, n.limit, n.used);
        if (!ok && k == "reserved, retried after a private probe") {
            t = Clock::now(); void* p = VirtualAlloc(nullptr, GiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); DWORD pe = p ? 0 : GetLastError(); if (p) VirtualFree(p, 0, MEM_RELEASE);
            bool again = VirtualAlloc(s->base + i * GiB, GiB, MEM_COMMIT, PAGE_READWRITE); DWORD ae = again ? 0 : GetLastError(); n = SystemCommit();
            printf("    probe error %lu, second try %s, error %lu, %.0f us, limit now %llu MiB\n", pe, again ? "ok" : "FAILED", ae, Us(t), n.limit);
        }
        fflush(stdout);
    }
    delete s; Release();
}
int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "costs";
    SYSTEM_INFO si; GetSystemInfo(&si); MEMORYSTATUSEX m{sizeof(m)}; GlobalMemoryStatusEx(&m);
    printf("%lu CPUs, %llu MiB RAM, %llu MiB free\n", si.dwNumberOfProcessors, m.ullTotalPhys / MiB, m.ullAvailPhys / MiB); Say("start");
    if (mode == "costs") Costs();
    if (mode == "growth") Growth(argv[2]);
    if (mode == "partial") {
        // What a refused 4 GiB guest allocation leaves behind when committed in blocks.
        Hog(2 * GiB); Section s{SEC_RESERVE}; u64 got = 0;
        for (u64 b : {512 * MiB, 32 * MiB, 4 * MiB, 2 * MiB, 64 * KiB}) while (got < 4 * GiB && VirtualAlloc(s.base + got, b, MEM_COMMIT, PAGE_READWRITE)) got += b;
        printf("  committed %llu of 4096 MiB before the refusal, error %lu\n", got / MiB, GetLastError()); Say("after the refusal");
        printf("  decommit: %d, error %lu\n", VirtualFree(s.base, got, MEM_DECOMMIT), GetLastError());
        void* p = VirtualAlloc(nullptr, 64 * MiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); printf("  64 MiB for the rest of the program: %s\n", p ? "ok" : "REFUSED");
    }
    if (mode == "hog") { u64 leave = strtoull(argv[2], nullptr, 10) * MiB; Hog(leave); FILE* f = fopen("hog.ready", "w"); fclose(f); Sleep(INFINITE); }
    return 0;
}
