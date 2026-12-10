#include "ai/AceJobs.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

namespace hem::ai {

namespace {
struct StemInfo { const char* name; const char* cls; };
// The 13 rows of the stem matrix and the ACE-Step track class each is
// pulled out as (ACE-Step knows 12 classes; banjo, slide and rhythm
// acoustic are all "guitar" to it).
constexpr StemInfo kStemInfo[AceJobs::kStems] = {
    {"01 Lead Vocal (Male)",                    "vocals"},
    {"02 Banjo Accompaniment",                  "guitar"},
    {"03 Fiddle Counter-Melody",                "strings"},
    {"04 808 Sub Bass",                         "bass"},
    {"05 Trap Hi-Hats",                         "drums"},
    {"06 Rhythm Acoustic",                      "guitar"},
    {"07 Slide Guitar",                         "guitar"},
    {"08 Harmonica / Pipes",                    "woodwinds"},
    {"09 Sub-Bass Layer",                       "bass"},
    {"10 Perc / FX",                            "percussion"},
    {"11 Melodic Synth/Pad",                    "synth"},
    {"12 Vocal Doubles / Ad-libs (Optional)",   "backing_vocals"},
    {"13 Full Mixdown Reference",               ""},
};

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::vector<std::uint8_t> readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
} // namespace

const char* AceJobs::trackClassFor(int row) noexcept { return kStemInfo[std::clamp(row, 0, kStems - 1)].cls; }
const char* AceJobs::stemName(int row) noexcept      { return kStemInfo[std::clamp(row, 0, kStems - 1)].name; }

AceJobs::AceJobs() : stop_(std::make_shared<std::atomic<bool>>(false)) {}

AceJobs::~AceJobs() {
    stop_->store(true);
    for (auto& j : jobs_) if (j.second.valid()) j.second.wait();
}

bool AceJobs::busy() const noexcept { return !jobs_.empty() || !queue_.empty(); }

bool AceJobs::launch(ReleaseTaskRequest req, std::string& status) {
    if (busy()) { status = "[ACE] Still working on the last request."; return false; }
    for (auto& s : stems_) s = Stem{};                    // a new song: old stems go
    stems_[kMixRow].state = State::Working;
    progress_.store(0.0f);
    jobs_.emplace_back(kMixRow, std::async(std::launch::async, &AceJobs::run, this, kMixRow, std::move(req)));
    status = "[ACE] Sent to ACE-Step at " + host_ + ":" + std::to_string(port_) + " -- making the song...";
    return true;
}

bool AceJobs::requestStem(int row, std::string& status) {
    if (row < 0 || row >= kMixRow) return false;
    if (stems_[kMixRow].state != State::Ready) {
        status = "[ACE] No song yet: press LAUNCH first, then pull its stems.";
        return false;
    }
    auto& s = stems_[static_cast<std::size_t>(row)];
    if (s.state == State::Working) return false;
    s = Stem{};
    s.state = State::Working;
    s.importWhenReady = true;
    queue_.push_back(row);                                // one ACE job at a time
    status = std::string("[ACE] Pulling \"") + stemName(row) + "\" out of the song (as " +
             trackClassFor(row) + ")...";
    return true;
}

AceJobs::Result AceJobs::run(int row, ReleaseTaskRequest req) {
    Result r; r.row = row;
    AceStepLocalBridge bridge;
    bridge.setServer(host_, port_);
    const auto stop = stop_;
    const auto post = bridge.postReleaseTask(req);
    if (!post.ok) {
        r.error = post.httpStatus == 0
            ? "could not reach ACE-Step at " + host_ + ":" + std::to_string(port_) + " (is it running?)"
            : "ACE-Step refused the request (HTTP " + std::to_string(post.httpStatus) + ")";
        return r;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        if (stop->load()) { r.error = "cancelled"; return r; }
        const auto q = bridge.pollQueryResult(post.taskId);
        if (q.ok && q.failed) { r.error = "ACE-Step says the task failed"; return r; }
        if (q.ok && q.completed) {
            const auto bytes = bridge.downloadAudio(q.stemAudioServerPath);
            if (bytes.size() < 44) { r.error = "the finished audio could not be downloaded"; return r; }
            std::error_code ec;
            std::filesystem::create_directories(outDir_ + "/ace", ec);
            char name[64];
            std::snprintf(name, sizeof name, "/ace/%s_%s.wav", post.taskId.substr(0, 12).c_str(),
                          row == kMixRow ? "mix" : trackClassFor(row));
            r.file = outDir_ + name;
            std::ofstream f(r.file, std::ios::binary);
            f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            r.ok = static_cast<bool>(f);
            if (!r.ok) r.error = "could not save " + r.file;
            progress_.store(1.0f);
            return r;
        }
        if (q.ok) progress_.store(std::clamp(q.progress01, 0.0f, 0.99f));
        if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(30)) {
            r.error = "ACE-Step took longer than 30 minutes";
            return r;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(q.ok ? 1500 : 3000));
    }
}

std::string AceJobs::poll() {
    std::string status;
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++it; continue; }
        const Result r = it->second.get();
        auto& s = stems_[static_cast<std::size_t>(r.row)];
        if (r.ok) {
            s.state = State::Ready;
            s.file  = r.file;
            status  = std::string("[ACE] Ready: ") + stemName(r.row) + " -> " + r.file;
        } else {
            s.state = State::Failed;
            s.error = r.error;
            status  = std::string("[ACE] ") + stemName(r.row) + ": " + r.error +
                      (r.row != kMixRow ? " (pulling stems needs an ACE-Step base or sft model)" : "");
        }
        it = jobs_.erase(it);
    }
    // Next queued stem, from the finished song.
    if (jobs_.empty() && !queue_.empty() && stems_[kMixRow].state == State::Ready) {
        const int row = queue_.front();
        queue_.erase(queue_.begin());
        ReleaseTaskRequest req;
        req.taskType    = "extract";
        req.instruction = "Extract the " + upper(trackClassFor(row)) + " track from the audio:";
        req.srcAudioWavBytes = readFile(stems_[kMixRow].file);
        req.srcAudioFilename = "song.wav";
        req.durationSeconds  = 0;
        progress_.store(0.0f);
        jobs_.emplace_back(row, std::async(std::launch::async, &AceJobs::run, this, row, std::move(req)));
    }
    return status;
}

void AceJobs::settle() {
    while (busy()) {
        for (auto& j : jobs_) if (j.second.valid()) j.second.wait();
        poll();
    }
}

} // namespace hem::ai
