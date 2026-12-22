#pragma once

#include "ai/AceStepLocalBridge.hpp"

#include <array>
#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace hem::ai {

// The ACE-Step Studio's background work (UI thread owns it; every network
// call runs on a worker so the window never freezes).
//
//   LAUNCH / SEND RIFF  -> one generated song (stem row 13, the mix)
//   a stem row's IMPORT -> if that stem has not been pulled yet, an
//                          "extract" task pulls it out of the song, then it
//                          is imported; if it has, it is imported again.
//
// ACE-Step 1.5 makes whole songs; separate parts come from its "extract"
// task, which needs a base/sft model (the turbo model cannot extract).
class AceJobs {
public:
    static constexpr int kStems = 13;
    static constexpr int kMixRow = 12;          // row 13: Full Mixdown Reference

    enum class State { Empty, Working, Ready, Failed };
    struct Stem {
        State       state = State::Empty;
        std::string file;            // local WAV once Ready
        std::string error;           // why it Failed
        int         importedTrack = -1;   // timeline track (row) it was imported to
        std::uint64_t importedId = 0;     // that track, wherever it moves
        bool        importWhenReady = false;
    };

    AceJobs();
    ~AceJobs();
    AceJobs(const AceJobs&)            = delete;
    AceJobs& operator=(const AceJobs&) = delete;

    void setServer(const std::string& host, int port) { host_ = host; port_ = port; }
    void setOutputDir(const std::string& dir) { outDir_ = dir; }

    // Start making the song. False (with a reason in status) if a job runs.
    bool launch(ReleaseTaskRequest req, std::string& status);
    // Pull stem `row` (0..11) out of the song. False if there is no song yet
    // or something is already running for that row.
    bool requestStem(int row, std::string& status);

    // UI frame: collect finished work. Returns a status line or "".
    std::string poll();
    bool  busy() const noexcept;
    float progress() const noexcept { return progress_.load(); }
    void  settle();   // wait for every job (tests / tools)

    const Stem& stem(int row) const { return stems_[static_cast<std::size_t>(row)]; }
    Stem&       stem(int row)       { return stems_[static_cast<std::size_t>(row)]; }

    // The ACE-Step track class each stem row is extracted as.
    static const char* trackClassFor(int row) noexcept;
    static const char* stemName(int row) noexcept;

private:
    struct Result { int row = -1; bool ok = false; std::string file, error; };
    Result run(int row, ReleaseTaskRequest req);

    std::string host_ = "127.0.0.1";
    int         port_ = 8001;
    std::string outDir_ = "./projects";
    std::array<Stem, kStems> stems_{};
    std::vector<std::pair<int, std::future<Result>>> jobs_;
    std::vector<int> queue_;                     // stems waiting their turn
    std::atomic<float> progress_{0.0f};
    std::shared_ptr<std::atomic<bool>> stop_;
};

} // namespace hem::ai
