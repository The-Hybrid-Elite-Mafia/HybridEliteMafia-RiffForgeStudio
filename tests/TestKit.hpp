#pragma once

#include <cstdio>
#include <string>

namespace hem::test {

inline int g_passes = 0;
inline int g_fails  = 0;

inline void check(bool condition, const char* name, const std::string& detail = {}) {
    std::printf("[%s] %s%s%s\n", condition ? "PASS" : "FAIL", name,
                detail.empty() ? "" : "  -- ", detail.c_str());
    if (condition) ++g_passes; else ++g_fails;
}

// Gate groups defined in their own translation units.
void runRealtimeGates();
void runTransportGates();
void runControlGates();
void runBounceGates();
void runLimiterGates();
void runAsioGates();
void runVst3Gates();
void runMixerGates();
void runRiffRepairGates();
void runBeatGates();
void runRiffLabGates();
void runForgeGates();
void runPianoRollGates();
void runSessionGates();
void runExportGates();
void runLatencyGates();
void runWindowGates();
void runEditGates();
void runSoundGates();

} // namespace hem::test
