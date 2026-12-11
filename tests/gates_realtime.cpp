// Real-time safety gates: what the audio thread is allowed to do, and what
// the UI thread may do to shared state while audio is running.

#include "AllocProbe.hpp"
#include "TestKit.hpp"

#include "audio/AudioIo.hpp"
#include "audio/CaptureBuffer.hpp"
#include "core/DbHelpers.hpp"
#include "core/SnapshotCell.hpp"
#include "daw/Timeline.hpp"
#include "daw/Transport.hpp"
#include "midi/PatternForge.hpp"
#include "project/BounceEngine.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace hem::test {

namespace {

using Clock = std::chrono::steady_clock;
using hem::ui::ParamId;

constexpr int    kSr  = 48000;
constexpr double kPi  = 3.14159265358979323846;

bool timedOut(Clock::time_point start, double seconds) {
    return std::chrono::duration<double>(Clock::now() - start).count() > seconds;
}

std::shared_ptr<hem::SourceBuffer> constSource(std::int64_t frames, float value) {
    auto s = std::make_shared<hem::SourceBuffer>();
    s->sampleRate  = kSr;
    s->numChannels = 1;
    s->channels.assign(1, std::vector<float>(static_cast<std::size_t>(frames), value));
    return s;
}

std::shared_ptr<hem::SourceBuffer> sineSource(std::int64_t frames, double hz, float amp) {
    auto s = std::make_shared<hem::SourceBuffer>();
    s->sampleRate  = kSr;
    s->numChannels = 1;
    s->channels.assign(1, std::vector<float>(static_cast<std::size_t>(frames)));
    for (std::int64_t i = 0; i < frames; ++i)
        s->channels[0][static_cast<std::size_t>(i)] =
            amp * static_cast<float>(std::sin(2.0 * kPi * hz * static_cast<double>(i) / kSr));
    return s;
}

hem::ClipPlacement placeAt(std::int64_t start, std::int64_t length, bool looped = false) {
    hem::ClipPlacement pl;
    pl.timelineStartSamples = start;
    pl.lengthSamples        = length;
    pl.looped               = looped;
    return pl;
}

float peakOf(const std::vector<float>& v) {
    float p = 0.0f;
    for (float s : v) p = std::max(p, std::fabs(s));
    return p;
}

bool sameAudio(const hem::project::WavBuffer& a, const hem::project::WavBuffer& b) {
    return a.sampleRate == b.sampleRate && a.channels == b.channels;
}

bool samePattern(const hem::midi::BeatPattern& a, const hem::midi::BeatPattern& b) {
    for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane) {
        const auto& ra = a.row(static_cast<hem::midi::DrumLane>(lane));
        const auto& rb = b.row(static_cast<hem::midi::DrumLane>(lane));
        if (ra.muted != rb.muted || ra.solo != rb.solo) return false;
        for (int s = 0; s < hem::midi::kStepCount; ++s) {
            const auto& x = ra.steps[static_cast<std::size_t>(s)];
            const auto& y = rb.steps[static_cast<std::size_t>(s)];
            if (x.on != y.on || x.velocity != y.velocity ||
                x.probability != y.probability || x.roll != y.roll)
                return false;
        }
    }
    return a.swing() == b.swing();
}

// ---------------------------------------------------------------------------

struct Tracked {
    static inline std::atomic<int> live{0};
    std::uint64_t a = 0;
    std::uint64_t b = ~std::uint64_t{0};
    Tracked() { live.fetch_add(1); }
    explicit Tracked(std::uint64_t v) : a(v), b(~v) { live.fetch_add(1); }
    Tracked(const Tracked&)            = delete;
    Tracked& operator=(const Tracked&) = delete;
    ~Tracked() { live.fetch_sub(1); }
};

void gate_SnapshotCell() {
    check(hem::SnapshotCell<Tracked>::kReaderIsLockFree,
          "SnapshotCell: reader path uses only lock-free atomics");

    {
        hem::SnapshotCell<Tracked> cell;
        auto p0 = cell.pin();
        cell.publish(std::make_unique<const Tracked>(1));
        check(p0->a == 0 && cell.retiredCount() == 1 && Tracked::live.load() == 2,
              "SnapshotCell: a pinned value survives a publish",
              "pinned a=" + std::to_string(p0->a) +
              " retired=" + std::to_string(cell.retiredCount()) +
              " live=" + std::to_string(Tracked::live.load()));
        {
            auto p1 = cell.pin();
            check(p1->a == 1, "SnapshotCell: a new pin sees the published value");
        }
        p0 = {};
        cell.publish(std::make_unique<const Tracked>(2));
        check(cell.retiredCount() == 0 && Tracked::live.load() == 1,
              "SnapshotCell: unpinned values are freed on the next publish",
              "retired=" + std::to_string(cell.retiredCount()) +
              " live=" + std::to_string(Tracked::live.load()));
    }
    check(Tracked::live.load() == 0, "SnapshotCell: nothing leaks at destruction",
          "live=" + std::to_string(Tracked::live.load()));

    // One writer, three readers. Every read must be internally consistent
    // (b == ~a) and never go backwards, and no reader may touch the heap.
    constexpr int           kReaders     = 3;
    constexpr std::uint64_t kMinPublish  = 50000;
    constexpr std::uint64_t kMinReads    = 2000;
    {
        hem::SnapshotCell<Tracked> cell;
        std::atomic<bool>          stop{false};
        std::atomic<std::uint64_t> reads[kReaders];
        std::atomic<std::uint64_t> torn{0}, backwards{0}, heapOps{0};
        for (auto& r : reads) r.store(0);

        std::vector<std::thread> readers;
        for (int i = 0; i < kReaders; ++i) {
            readers.emplace_back([&, i] {
                const auto h0 = threadAllocCounts();
                std::uint64_t last = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    const auto pin = cell.pin();
                    const std::uint64_t a = pin->a;
                    const std::uint64_t b = pin->b;
                    if (b != ~a)  torn.fetch_add(1);
                    if (a < last) backwards.fetch_add(1);
                    last = a;
                    reads[i].fetch_add(1, std::memory_order_relaxed);
                }
                const auto h1 = threadAllocCounts();
                heapOps.fetch_add((h1.allocs - h0.allocs) + (h1.frees - h0.frees));
            });
        }

        const auto start = Clock::now();
        std::uint64_t published = 0;
        auto readersBusy = [&] {
            for (auto& r : reads) if (r.load() < kMinReads) return false;
            return true;
        };
        while ((published < kMinPublish || !readersBusy()) && !timedOut(start, 20.0)) {
            ++published;
            cell.publish(std::make_unique<const Tracked>(published));
        }
        stop.store(true);
        for (auto& t : readers) t.join();

        check(published >= kMinPublish && readersBusy(),
              "SnapshotCell stress: writer and readers really overlapped",
              "published=" + std::to_string(published) +
              " reads0=" + std::to_string(reads[0].load()));
        check(torn.load() == 0 && backwards.load() == 0,
              "SnapshotCell stress: every read is consistent and monotonic",
              "torn=" + std::to_string(torn.load()) +
              " backwards=" + std::to_string(backwards.load()));
        check(heapOps.load() == 0,
              "SnapshotCell stress: readers never allocate or free",
              "heap ops on reader threads=" + std::to_string(heapOps.load()));
        cell.publish(std::make_unique<const Tracked>(0));
        check(cell.retiredCount() == 0 && Tracked::live.load() == 1,
              "SnapshotCell stress: every retired value was reclaimed",
              "retired=" + std::to_string(cell.retiredCount()) +
              " live=" + std::to_string(Tracked::live.load()));
    }
}

// ---------------------------------------------------------------------------

void gate_AudioThread_NoHeap() {
    // Prove the probe is live before trusting a zero from it.
    {
        const auto c0 = threadAllocCounts();
        void* p = ::operator new(64);
        ::operator delete(p);
        const auto c1 = threadAllocCounts();
        check(c1.allocs == c0.allocs + 1 && c1.frees == c0.frees + 1,
              "Alloc probe: counts one new and one delete on this thread",
              "allocs+" + std::to_string(c1.allocs - c0.allocs) +
              " frees+" + std::to_string(c1.frees - c0.frees));
    }

    const std::size_t block = 512;

    // Single-threaded: everything the callback can do in one session --
    // beats, metronome, looped clips on two tracks, live input capture
    // (including ring overflow), and odd device callback sizes.
    {
        hem::ui::ParamBus   bus;
        hem::ui::EngineGlue glue(kSr);
        auto& tl = glue.timeline();
        const auto src = sineSource(kSr, 220.0, 0.4f);
        tl.addClipToTrack(tl.addTrack("A"), src, placeAt(0, 100LL * kSr, true));
        tl.addClipToTrack(tl.addTrack("B"), src, placeAt(4800, 100LL * kSr, true));

        bus.set(ParamId::TransportMetronome, 1.0f);
        bus.set(hem::ui::ParamId::Track_RecordArm, 1.0f);
        bus.fire(ParamId::TransportRecord);
        glue.sync(bus);

        hem::audio::AudioIo io(kSr, block, glue, bus);
        io.setInputChannels(2);
        std::vector<float> in(4096 * 2, 0.25f), out(4096 * 2, 0.0f);

        for (int b = 0; b < 8; ++b) io.processBlock(in.data(), out.data());

        float peak = 0.0f;
        const auto h0 = threadAllocCounts();
        for (int b = 0; b < 3000; ++b) {
            io.processBlock(in.data(), out.data());
            for (std::size_t i = 0; i < block * 2; ++i)
                peak = std::max(peak, std::fabs(out[i]));
        }
        const std::size_t odd[] = {480, 1, 513, 37, 1024, 2000, 4096};
        for (std::size_t n : odd) io.process(in.data(), out.data(), n);
        const auto h1 = threadAllocCounts();

        check(h1.allocs == h0.allocs && h1.frees == h0.frees,
              "Audio callback: zero heap allocations and zero frees over 3000 blocks",
              "allocs=" + std::to_string(h1.allocs - h0.allocs) +
              " frees=" + std::to_string(h1.frees - h0.frees));
        check(peak > 0.05f,
              "Audio callback: the measured blocks were really producing sound",
              "peak=" + std::to_string(peak));
        const auto cap = static_cast<std::int64_t>(io.capture().ringCapacityFrames());
        check(io.capture().droppedFrames() > 0 && io.capture().framesCaptured() == cap,
              "Audio callback: capture overflow was exercised and stayed bounded",
              "dropped=" + std::to_string(io.capture().droppedFrames()) +
              " kept=" + std::to_string(io.capture().framesCaptured()) +
              " ring=" + std::to_string(cap));
    }

    // Two threads: the callback runs flat out while the UI thread edits the
    // timeline and beat pattern, moves controls, starts and stops takes.
    // Retired snapshots must be freed on the UI thread, never here.
    {
        hem::ui::ParamBus   bus;
        hem::ui::EngineGlue glue(kSr);
        auto& tl = glue.timeline();
        const auto src = sineSource(kSr, 330.0, 0.3f);
        tl.addClipToTrack(tl.addTrack("A"), src, placeAt(0, 100LL * kSr, true));

        bus.set(hem::ui::ParamId::Track_RecordArm, 1.0f);
        bus.fire(ParamId::TransportRecord);
        glue.sync(bus);

        hem::audio::AudioIo io(kSr, block, glue, bus);
        io.setInputChannels(2);

        std::atomic<bool>          go{false}, stop{false};
        std::atomic<std::uint64_t> blocks{0}, heapAllocs{0}, heapFrees{0};
        std::thread audio([&] {
            std::vector<float> in(block * 2, 0.1f), out(block * 2, 0.0f);
            while (!go.load()) std::this_thread::yield();
            const auto h0 = threadAllocCounts();
            while (!stop.load(std::memory_order_relaxed)) {
                io.processBlock(in.data(), out.data());
                blocks.fetch_add(1, std::memory_order_relaxed);
            }
            const auto h1 = threadAllocCounts();
            heapAllocs.store(h1.allocs - h0.allocs);
            heapFrees.store(h1.frees - h0.frees);
        });

        const auto start = Clock::now();
        go.store(true);
        std::uint64_t edits = 0;
        std::int64_t  committed = 0;
        // Run at least 4000 edits and 4000 blocks, and on until a take has
        // been committed (the threads can interleave coarsely on a busy
        // machine); never longer than 20 s.
        while ((edits < 4000 || blocks.load() < 4000 || committed == 0) &&
               !timedOut(start, 20.0)) {
            if (edits % 4 == 0) {
                tl.clear();
                tl.addClipToTrack(tl.addTrack("A"), src, placeAt(0, 100LL * kSr, true));
            } else {
                tl.track(0).setMute((edits & 1) != 0);
                tl.track(0).setGain(0.5f + 0.001f * static_cast<float>(edits % 100));
                tl.rebuildSnapshot();
            }
            glue.editBeatPattern()
                ->row(hem::midi::DrumLane::Deep808Sub)
                .steps[static_cast<std::size_t>(edits % 32)].on = (edits % 3 == 0);
            bus.set(ParamId::Track_MasterFader, 0.5f + 0.0001f * static_cast<float>(edits % 1000));
            if (edits % 400 == 199) bus.fire(ParamId::TransportStop);
            if (edits % 400 == 399) bus.fire(ParamId::TransportRecord);
            glue.sync(bus);
            committed += io.capture().onTransportEdge(glue.transport().state(), tl, 0);
            ++edits;
        }
        stop.store(true);
        audio.join();

        check(edits >= 4000 && blocks.load() >= 4000,
              "Audio + UI threads: both really ran against each other",
              "edits=" + std::to_string(edits) + " blocks=" + std::to_string(blocks.load()));
        check(heapAllocs.load() == 0 && heapFrees.load() == 0,
              "Audio thread: zero heap allocations and zero frees while the UI edits everything",
              "allocs=" + std::to_string(heapAllocs.load()) +
              " frees=" + std::to_string(heapFrees.load()));
        check(committed > 0,
              "Audio + UI threads: takes were recorded and committed during the run",
              "committed frames=" + std::to_string(committed));
    }
}

// ---------------------------------------------------------------------------

void gate_CaptureBuffer_LockFree() {
    check(std::atomic<std::size_t>::is_always_lock_free &&
          std::atomic<bool>::is_always_lock_free,
          "CaptureBuffer: ring indices and arm flag are lock-free atomics");

    // Overflow keeps the channels aligned and counts exactly what it dropped.
    {
        hem::audio::CaptureBuffer cap(kSr);
        cap.setArmed(true);
        const std::size_t ring  = cap.ringCapacityFrames();
        const std::size_t total = ring + 1000;
        std::vector<float> blockBuf(512 * 2);
        std::size_t sent = 0;
        while (sent < total) {
            const std::size_t n = std::min<std::size_t>(512, total - sent);
            for (std::size_t f = 0; f < n; ++f) {
                blockBuf[2 * f    ] =  static_cast<float>((sent + f) % 65536);
                blockBuf[2 * f + 1] = -static_cast<float>((sent + f) % 65536);
            }
            cap.pushInput(blockBuf.data(), n, 2);
            sent += n;
        }
        const auto kept = cap.framesCaptured();
        check(kept == static_cast<std::int64_t>(ring) && cap.droppedFrames() == 1000,
              "CaptureBuffer overflow: keeps exactly one ring, counts the rest as dropped",
              "kept=" + std::to_string(kept) + " dropped=" + std::to_string(cap.droppedFrames()));

        hem::Timeline tl(kSr);
        tl.addTrack("REC");
        cap.commitToTimeline(tl, 0, 0);
        const auto& src = *tl.track(0).clips().front().source;
        std::size_t misaligned = 0;
        for (std::size_t f = 0; f < ring; ++f) {
            const float want = static_cast<float>(f % 65536);
            if (src.channels[0][f] != want || src.channels[1][f] != -want) ++misaligned;
        }
        check(src.numChannels == 2 && misaligned == 0,
              "CaptureBuffer overflow: left and right stay sample-aligned",
              "misaligned frames=" + std::to_string(misaligned));
    }

    // Producer thread pushes while the consumer thread pumps: nothing lost,
    // duplicated, reordered or shifted between channels.
    {
        hem::audio::CaptureBuffer cap(kSr);
        cap.setArmed(true);
        constexpr std::size_t kBlock  = 256;
        constexpr std::size_t kBlocks = 4000;          // 1,024,000 frames < 2^24
        std::atomic<bool>          done{false};
        std::atomic<std::uint64_t> heapOps{0};

        std::thread producer([&] {
            std::vector<float> buf(kBlock * 2);
            const auto h0 = threadAllocCounts();
            for (std::size_t b = 0; b < kBlocks; ++b) {
                for (std::size_t f = 0; f < kBlock; ++f) {
                    const float v = static_cast<float>(b * kBlock + f);
                    buf[2 * f] = v;
                    buf[2 * f + 1] = -v;
                }
                // A real device is paced by its clock; here, wait for room.
                while (cap.pendingFrames() + kBlock > cap.ringCapacityFrames())
                    std::this_thread::yield();
                cap.pushInput(buf.data(), kBlock, 2);
            }
            const auto h1 = threadAllocCounts();
            heapOps.store((h1.allocs - h0.allocs) + (h1.frees - h0.frees));
            done.store(true);
        });
        while (!done.load()) cap.pump();
        producer.join();

        const auto frames = cap.framesCaptured();
        hem::Timeline tl(kSr);
        tl.addTrack("REC");
        cap.commitToTimeline(tl, 0, 0);
        const auto& src = *tl.track(0).clips().front().source;
        std::size_t wrong = 0;
        for (std::size_t f = 0; f < src.channels[0].size(); ++f) {
            const float v = static_cast<float>(f);
            if (src.channels[0][f] != v || src.channels[1][f] != -v) ++wrong;
        }
        check(frames == static_cast<std::int64_t>(kBlock * kBlocks) &&
              cap.droppedFrames() == 0 && wrong == 0,
              "CaptureBuffer two-thread: 1,024,000 frames arrive complete, in order, aligned",
              "frames=" + std::to_string(frames) +
              " dropped=" + std::to_string(cap.droppedFrames()) +
              " wrong=" + std::to_string(wrong));
        check(heapOps.load() == 0,
              "CaptureBuffer two-thread: the pushing thread never touches the heap",
              "heap ops=" + std::to_string(heapOps.load()));
    }
}

// ---------------------------------------------------------------------------

void gate_Timeline_ConcurrentEditWhilePlaying() {
    // A constant 0.25 source through a centre-panned unity track renders as
    // one flat level per track, so every block the reader renders must be
    // exactly 0, 1 or 2 tracks' worth -- anything else is a torn read.
    const float v   = 0.25f * static_cast<float>(std::cos(kPi / 4.0));
    const auto  src = constSource(1 << 16, 0.25f);
    const auto  pl  = placeAt(0, 1 << 16);

    hem::Timeline tl(kSr);
    std::atomic<bool>          stop{false};
    std::atomic<std::uint64_t> blocks{0}, bad{0}, heapOps{0};
    std::atomic<unsigned>      seenLevels{0};

    std::thread reader([&] {
        std::vector<float> buf(2 * 256, 0.0f);
        std::int64_t pos = 0;
        const auto h0 = threadAllocCounts();
        while (!stop.load(std::memory_order_relaxed)) {
            tl.renderBlock(pos, 256, buf.data());
            const float first = buf[0];
            const int   level = static_cast<int>(std::lround(first / v));
            bool ok = level >= 0 && level <= 2 &&
                      std::fabs(first - static_cast<float>(level) * v) < 1e-5f;
            for (float s : buf) if (s != first) ok = false;
            if (!ok) bad.fetch_add(1);
            else     seenLevels.fetch_or(1u << level);
            pos = (pos + 256) % 32768;
            blocks.fetch_add(1, std::memory_order_relaxed);
        }
        const auto h1 = threadAllocCounts();
        heapOps.store((h1.allocs - h0.allocs) + (h1.frees - h0.frees));
    });

    const auto start = Clock::now();
    std::uint64_t cycles = 0;
    // At least 3000 cycles and 3000 blocks, and on until the reader has
    // seen two different track counts; never longer than 20 s.
    const auto distinctSeen = [&] {
        const unsigned m = seenLevels.load();
        return (m & 1u) + ((m >> 1) & 1u) + ((m >> 2) & 1u);
    };
    while ((cycles < 3000 || blocks.load() < 3000 || distinctSeen() < 2) &&
           !timedOut(start, 20.0)) {
        tl.clear();                                             // 0 tracks
        const int a = tl.addTrack("A");
        tl.addClipToTrack(a, src, pl);                          // 1 track
        const int b = tl.addTrack("B");
        tl.addClipToTrack(b, src, pl);                          // 2 tracks
        tl.track(a).setMute(true);
        tl.rebuildSnapshot();                                   // 1 audible
        tl.track(a).setMute(false);
        tl.track(b).setSolo(true);
        tl.rebuildSnapshot();                                   // solo -> 1 audible
        ++cycles;
    }
    stop.store(true);
    reader.join();

    const unsigned seen = seenLevels.load();
    const int distinct  = static_cast<int>((seen & 1u) + ((seen >> 1) & 1u) + ((seen >> 2) & 1u));
    check(cycles >= 3000 && blocks.load() >= 3000 && distinct >= 2,
          "Timeline edit-while-playing: reader really saw the timeline change under it",
          "cycles=" + std::to_string(cycles) + " blocks=" + std::to_string(blocks.load()) +
          " distinct levels=" + std::to_string(distinct));
    check(bad.load() == 0,
          "Timeline edit-while-playing: every block came from one whole snapshot",
          "torn/invalid blocks=" + std::to_string(bad.load()));
    check(heapOps.load() == 0,
          "Timeline edit-while-playing: render thread never allocates or frees",
          "heap ops=" + std::to_string(heapOps.load()));
    tl.rebuildSnapshot();
    check(tl.retiredSnapshotCount() == 0,
          "Timeline edit-while-playing: no retired snapshots pile up",
          "retired=" + std::to_string(tl.retiredSnapshotCount()));
}

// ---------------------------------------------------------------------------

void gate_Bounce_IsolatedFromLiveEngine() {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(kSr);
    glue.sync(bus);

    auto& tl = glue.timeline();
    const auto gtr = sineSource(kSr, 220.0, 0.5f);
    const auto fid = sineSource(kSr, 440.0, 0.5f);
    tl.addClipToTrack(tl.addTrack("Gtr"), gtr, placeAt(0, kSr));
    tl.addClipToTrack(tl.addTrack("Fiddle Muted"), fid, placeAt(0, kSr));
    tl.track(1).setMute(true);
    tl.rebuildSnapshot();

    bus.set(ParamId::TransportMetronome, 1.0f);
    glue.transport().setState(hem::Transport::State::Paused);
    glue.transport().setPositionSamples(12345);
    const hem::midi::BeatPattern patternBefore = glue.beatPattern();

    auto liveUntouched = [&] {
        return glue.transport().state() == hem::Transport::State::Paused &&
               glue.transport().positionSamples() == 12345 &&
               samePattern(glue.beatPattern(), patternBefore) &&
               !tl.track(0).mute() && tl.track(1).mute() &&
               !tl.track(0).solo() && !tl.track(1).solo() &&
               bus.get(ParamId::TransportPlay) == 0.0f;
    };

    const auto a = hem::project::renderMix(glue, bus, 1.0);
    const auto b = hem::project::renderMix(glue, bus, 1.0);
    check(a.numChannels == 2 && a.numFrames() == kSr && peakOf(a.channels[0]) > 0.05f,
          "Bounce: one second renders exactly 48000 audible stereo frames",
          "frames=" + std::to_string(a.numFrames()) +
          " peak=" + std::to_string(peakOf(a.channels[0])));
    check(sameAudio(a, b),
          "Bounce: two bounces of the same project are bit-identical");
    check(liveUntouched(),
          "Bounce: live transport, position, pattern, mute/solo and triggers untouched");

    // Track stems: each file holds exactly its own track, scaled by the
    // centre pan law and the master fader, with no beat-lane bleed.
    const std::string dir = "build/_rt_stems";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const int n = hem::project::bounceTimelineStemsToDir(glue, bus, dir, 1.0);
    const auto s1 = hem::project::readWav(dir + "/01_Gtr.wav");
    const auto s2 = hem::project::readWav(dir + "/02_Fiddle_Muted.wav");
    const float k = static_cast<float>(std::cos(kPi / 4.0)) *
                    hem::faderGain(bus.get(ParamId::Track_MasterFader));
    auto maxErr = [&](const hem::project::WavBuffer& got, const hem::SourceBuffer& want) {
        if (got.numChannels != 2 || got.numFrames() != want.frames()) return 1.0e9f;
        float e = 0.0f;
        for (std::size_t i = 0; i < want.channels[0].size(); ++i) {
            e = std::max(e, std::fabs(got.channels[0][i] - want.channels[0][i] * k));
            e = std::max(e, std::fabs(got.channels[1][i] - want.channels[0][i] * k));
        }
        return e;
    };
    const float e1 = maxErr(s1, *gtr);
    const float e2 = maxErr(s2, *fid);
    check(n == 2 && e1 < 1e-6f && e2 < 1e-6f,
          "Track stems: each stem equals its own track's audio sample for sample",
          "stems=" + std::to_string(n) + " maxErr1=" + std::to_string(e1) +
          " maxErr2=" + std::to_string(e2));
    check(liveUntouched(), "Track stems: live engine untouched after export");

    // Lane stems: each file holds one beat lane and nothing else, so the
    // five files must add back up to the beats-only mix.
    {
        const bool lanesOk = hem::project::bounceStemsToDir(glue, bus, dir, 1.0);
        hem::ui::EngineGlue beatsOnly(kSr);
        beatsOnly.setBeatPattern(glue.beatPattern());
        const auto beatMix = hem::project::renderMix(beatsOnly, bus, 1.0);

        const char* const laneFiles[] = {"01_808.wav", "02_hats.wav", "03_banjo.wav",
                                         "04_slide.wav", "05_fiddle.wav"};
        std::vector<float> sum(static_cast<std::size_t>(kSr), 0.0f);
        bool  shapesOk = true;
        float peak808  = 0.0f;
        for (const char* f : laneFiles) {
            const auto w = hem::project::readWav(dir + "/" + f);
            if (w.numChannels != 2 || w.numFrames() != kSr) { shapesOk = false; continue; }
            if (f == laneFiles[0]) peak808 = peakOf(w.channels[0]);
            for (std::size_t i = 0; i < sum.size(); ++i) sum[i] += w.channels[0][i];
        }
        float err = 0.0f;
        for (std::size_t i = 0; i < sum.size(); ++i)
            err = std::max(err, std::fabs(sum[i] - beatMix.channels[0][i]));
        check(lanesOk && shapesOk && err < 1e-4f && peak808 > 0.01f &&
              peakOf(beatMix.channels[0]) > 0.01f,
              "Lane stems: the five lane files sum back to the beats-only mix",
              "max error=" + std::to_string(err) + " 808 stem peak=" + std::to_string(peak808) +
              " beat mix peak=" + std::to_string(peakOf(beatMix.channels[0])));
        check(liveUntouched(), "Lane stems: live engine untouched after export");
    }
    std::filesystem::remove_all(dir, ec);

    // The metronome must never be printed into a bounce.
    {
        hem::ui::ParamBus   mbus;
        hem::ui::EngineGlue mglue(kSr);
        mbus.set(ParamId::TransportMetronome, 1.0f);
        mglue.sync(mbus);
        {
            auto edit = mglue.editBeatPattern();
            for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
                for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
                    st.on = false;
        }
        const auto silent = hem::project::renderMix(mglue, mbus, 2.0);
        const float p = std::max(peakOf(silent.channels[0]), peakOf(silent.channels[1]));
        check(p == 0.0f, "Bounce: metronome on + empty project renders pure silence",
              "peak=" + std::to_string(p));
    }

    // Bounce while the live callback is running on the same engine: the
    // file must come out identical to the one made with audio idle.
    {
        glue.transport().setPositionSamples(0);
        glue.transport().setState(hem::Transport::State::Playing);
        hem::audio::AudioIo live(kSr, 512, glue, bus);
        std::atomic<bool>          stop{false};
        std::atomic<std::uint64_t> blocks{0};
        std::thread audio([&] {
            std::vector<float> out(512 * 2, 0.0f);
            while (!stop.load(std::memory_order_relaxed)) {
                live.processBlock(nullptr, out.data());
                blocks.fetch_add(1, std::memory_order_relaxed);
            }
        });
        while (blocks.load() < 50) std::this_thread::yield();
        const std::uint64_t before = blocks.load();
        const auto c = hem::project::renderMix(glue, bus, 1.0);
        const std::uint64_t during = blocks.load() - before;
        stop.store(true);
        audio.join();
        check(during > 0 && sameAudio(a, c),
              "Bounce during live playback: bit-identical to the idle bounce",
              "live blocks rendered during bounce=" + std::to_string(during));
    }
}

// ---------------------------------------------------------------------------

void gate_FileNew_ResetsSession() {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(kSr);
    glue.sync(bus);

    auto& tl = glue.timeline();
    const auto src = sineSource(kSr, 220.0, 0.5f);
    tl.addClipToTrack(tl.addTrack("A"), src, placeAt(0, kSr));
    tl.addClipToTrack(tl.addTrack("B"), src, placeAt(0, kSr));
    bus.set(ParamId::SessionBpm, 174.0f);
    bus.set(ParamId::Track_MasterFader, 0.2f);
    {
        auto edit = glue.editBeatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
                st.on = false;
    }
    glue.transport().setState(hem::Transport::State::Playing);
    glue.transport().setPositionSamples(999);

    const std::string dir = "build/_rt_new";
    bus.fire(ParamId::FileNew);
    const std::string msg = hem::project::dispatchFileCommands(glue, bus, dir);

    std::vector<float> out(2 * 1024, 1.0f);
    tl.renderBlock(0, 1024, out.data());

    check(msg.find("New project") != std::string::npos && tl.numTracks() == 0 &&
          peakOf(out) == 0.0f,
          "NEW: returns, removes every track, timeline renders silence",
          msg + " tracks=" + std::to_string(tl.numTracks()));
    check(bus.get(ParamId::SessionBpm) == 120.0f &&
          bus.get(ParamId::Track_MasterFader) == 0.75f,
          "NEW: controls return to their defaults",
          "bpm=" + std::to_string(bus.get(ParamId::SessionBpm)) +
          " master=" + std::to_string(bus.get(ParamId::Track_MasterFader)));
    check(glue.transport().state() == hem::Transport::State::Stopped &&
          glue.transport().positionSamples() == 0,
          "NEW: transport stopped at the start");
    check(samePattern(glue.beatPattern(), hem::midi::BeatPattern{}),
          "NEW: beat pattern is empty, so PLAY plays only your own audio");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------

struct CallbackRun {
    std::vector<float> out;
    std::vector<float> takeL, takeR;
};

CallbackRun runWithCallbackSizes(const std::vector<std::size_t>& sizes, std::size_t total) {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(kSr);
    auto& tl = glue.timeline();
    tl.addClipToTrack(tl.addTrack("A"), sineSource(kSr, 220.0, 0.4f), placeAt(1000, kSr));
    bus.set(hem::ui::ParamId::Track_RecordArm, 1.0f);
    bus.fire(ParamId::TransportRecord);
    glue.sync(bus);

    hem::audio::AudioIo io(kSr, 512, glue, bus);
    io.setInputChannels(2);

    std::vector<float> in(total * 2);
    for (std::size_t f = 0; f < total; ++f) {
        in[2 * f]     =  static_cast<float>(f);
        in[2 * f + 1] = -static_cast<float>(f);
    }
    CallbackRun r;
    r.out.assign(total * 2, 0.0f);
    std::size_t pos = 0, k = 0;
    while (pos < total) {
        const std::size_t n = std::min(sizes[k++ % sizes.size()], total - pos);
        io.process(in.data() + 2 * pos, r.out.data() + 2 * pos, n);
        pos += n;
    }
    tl.addTrack("REC");
    io.capture().commitToTimeline(tl, 1, 0);
    if (!tl.track(1).clips().empty()) {
        const auto& src = *tl.track(1).clips().front().source;
        r.takeL = src.channels[0];
        if (src.numChannels > 1) r.takeR = src.channels[1];
    }
    return r;
}

void gate_AudioIo_AnyCallbackSize() {
    const std::size_t total = 20000;
    const auto fixed = runWithCallbackSizes({512}, total);
    const auto odd   = runWithCallbackSizes({480, 1, 513, 37, 1024, 2000, 7}, total);

    check(peakOf(fixed.out) > 0.05f && fixed.out == odd.out,
          "Device callback sizes: 480/1/513/37/1024/2000/7-frame callbacks render "
          "the same samples as fixed 512",
          "peak=" + std::to_string(peakOf(fixed.out)));

    auto rampOk = [&](const CallbackRun& r) {
        if (r.takeL.size() != total || r.takeR.size() != total) return false;
        for (std::size_t f = 0; f < total; ++f)
            if (r.takeL[f] != static_cast<float>(f) || r.takeR[f] != -static_cast<float>(f))
                return false;
        return true;
    };
    check(rampOk(fixed) && rampOk(odd),
          "Device callback sizes: recorded take is the exact input, no gaps or repeats",
          "fixed take=" + std::to_string(fixed.takeL.size()) +
          " odd take=" + std::to_string(odd.takeL.size()));
}

} // namespace

void runRealtimeGates() {
    gate_SnapshotCell();
    gate_AudioThread_NoHeap();
    gate_CaptureBuffer_LockFree();
    gate_Timeline_ConcurrentEditWhilePlaying();
    gate_Bounce_IsolatedFromLiveEngine();
    gate_FileNew_ResetsSession();
    gate_AudioIo_AnyCallbackSize();
}

} // namespace hem::test
