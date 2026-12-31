#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "common/thread.h"
// PERF-GT7-1184: a compile thread goes to the race's home and back, also while the process's default stays the race's.
static int TestHome(ULONG process, ULONG home) {
    const auto own = [] {
        ULONG needed = 0;
        GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &needed);
        std::vector<ULONG> ids(needed);
        if (needed) GetThreadSelectedCpuSets(GetCurrentThread(), ids.data(), needed, &needed);
        return ids;
    };
    Common::PreferCompileCores();
    const auto usual = own();
    if (usual.empty()) { std::puts("no compile cores here; home check skipped"); return 0; }
    const Common::CompileHome race{.builders = {home}, .process_default = {process}}, trial{.process_default = {process}};
    Common::SetCompileHome(race);
    if (!SetProcessDefaultCpuSets(GetCurrentProcess(), &process, 1)) return 20;
    if (own() != usual) return 21; // only between two jobs
    Common::FollowCompileHome(true);
    // FIX-SGT-587
    if (Common::HybridCpu()) {
        if (own() != usual) return 30;
        Common::ReleaseCompileCores();
        if (!own().empty()) return 31;
        if (!SetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0)) return 32;
        Common::SetCompileHome({});
        Common::SetCompileHome(race);
        Common::FollowCompileHome(false);
        if (!own().empty()) return 33;
        Common::SetCompileHome({});
        std::puts("hybrid compile selection preserved and released");
        return 0;
    }
    if (own() != race.builders) return 22;
    Common::ReleaseCompileCores();
    if (!own().empty()) return 23;
    Common::PreferCompileCores();
    if (own() != race.builders) return 24;
    Common::SetCompileHome(trial);
    Common::FollowCompileHome(true);
    if (own() != usual) return 25;
    Common::SetCompileHome(race);
    Common::FollowCompileHome(true);
    if (own() != race.builders) return 26;
    SetProcessDefaultCpuSets(GetCurrentProcess(), nullptr, 0);
    Common::SetCompileHome({});
    Common::FollowCompileHome(true);
    if (own() != usual) return 27;
    Common::ReleaseCompileCores();
    Common::SetCompileHome(race); // a translator: no cores of its own otherwise
    Common::FollowCompileHome(false);
    if (own() != race.builders) return 28;
    Common::SetCompileHome({});
    Common::FollowCompileHome(false);
    if (!own().empty()) return 29;
    std::puts("compile threads go to the race's home and back");
    return 0;
}
int main() {
    unsigned count = 0;
    bool saw_self = false;
    const auto self = GetCurrentThreadId();
    const bool walked = Common::ForEachProcessThread(THREAD_QUERY_LIMITED_INFORMATION,
        [&](void* handle, unsigned long id) {
            if (!handle || GetThreadId(static_cast<HANDLE>(handle)) != id) std::abort();
            ++count;
            saw_self |= id == self;
            return false;
        });
    std::printf("walked=%d count=%u saw_self=%d\n", walked, count, saw_self);
    if (!walked || !count || !saw_self) return 1;
    ULONG bytes=0;
    GetSystemCpuSetInformation(nullptr,0,&bytes,GetCurrentProcess(),0);
    if (!bytes) { std::puts("CPU sets unavailable; restriction check skipped"); return 0; }
    std::vector<unsigned char> data(bytes);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(data.data()),bytes,&bytes,GetCurrentProcess(),0)) return 2;
    const auto* first=reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(data.data());
    const ULONG selected=first->CpuSet.Id;
    if (std::getenv("SHADGT_POLICY_TEST_HOME")) {
        if (first->Size >= bytes) {
            std::puts("no second CPU set; home check skipped");
            return 0;
        }
        return TestHome(selected, reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(data.data() + first->Size)->CpuSet.Id);
    }
    if (std::getenv("SHADGT_POLICY_TEST_LATE")) {
        _putenv_s("SHADGT_COMPILE_CORES","0");
        _putenv_s("SHADGT_CORE_OWNERS","2");
        Common::UpdateCoreOwner(1,true);
        ULONG needed=0;
        GetProcessDefaultCpuSets(GetCurrentProcess(),nullptr,0,&needed);
        if (!needed) { std::puts("owner policy unavailable; late-change check skipped"); return 0; }
        std::vector<ULONG> owned(needed);
        if (!GetProcessDefaultCpuSets(GetCurrentProcess(),owned.data(),needed,&needed)) return 10;
        ULONG changed=selected;
        if (owned.size()==1 && owned[0]==changed) { std::puts("no distinct selection; late-change check skipped"); return 0; }
        if (!SetProcessDefaultCpuSets(GetCurrentProcess(),&changed,1)) return 11;
        Common::UpdateCoreOwner(1,false);
        ULONG actual=0;needed=0;
        if (!GetProcessDefaultCpuSets(GetCurrentProcess(),&actual,1,&needed) || needed!=1 || actual!=changed) return 12;
        needed=0;
        if (!GetThreadSelectedCpuSets(GetCurrentThread(),nullptr,0,&needed) || needed!=0) return 13;
        std::puts("late external process selection preserved and owned thread selection released");
        return 0;
    }
    if (!SetProcessDefaultCpuSets(GetCurrentProcess(),&selected,1)) return 3;
    if (!SetThreadSelectedCpuSets(GetCurrentThread(),&selected,1)) return 5;
    Common::PreferCompileCores();
    Common::UpdateCoreOwner(1,true);
    Common::ReleaseCompileCores();
    Common::UpdateCoreOwner(1,false);
    ULONG actual=0,needed=0;
    if (!GetProcessDefaultCpuSets(GetCurrentProcess(),&actual,1,&needed) || needed!=1 || actual!=selected) return 4;
    actual=needed=0;
    if (!GetThreadSelectedCpuSets(GetCurrentThread(),&actual,1,&needed) || needed!=1 || actual!=selected) return 6;
    const int before=GetThreadPriority(GetCurrentThread());
    if (before==THREAD_PRIORITY_ERROR_RETURN) return 7;
    Common::BeginForegroundCompile();
    Common::BeginForegroundCompile();
    Common::EndForegroundCompile();
    Common::EndForegroundCompile();
    if (GetThreadPriority(GetCurrentThread())!=before) return 8;
    actual=needed=0;
    if (!GetThreadSelectedCpuSets(GetCurrentThread(),&actual,1,&needed) || needed!=1 || actual!=selected) return 9;
    std::puts("existing process and thread CPU selections preserved");
    return 0;
}
