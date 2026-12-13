#pragma once
// HitMemory: the plugin's side of Keep (music-suite docs/SERPE_KEEP.md).
//
// Serpe has no record button: it remembers what it played, and Keep turns any
// stretch of that into a take. In the web version the page plays its own notes
// and remembers them itself (apps/serpe/engine/keep.js). In the plugin the C++
// engine plays them, so the engine has to remember: every note-on it emits is
// written here, on the audio thread, and the editor reads the memory back on the
// message thread when the page asks for it.
//
// One writer (the audio thread), any number of readers (the message thread).
// Lock-free and allocation-free on the writer: a fixed ring of entries, each two
// 64-bit atomics, and a running count published with release ordering. A reader
// copies the newest entries, then reads the count again and drops any entry the
// writer may have reached in the meantime, so a torn entry is never returned.
//
// This is a log of what was played, never a clock: nothing in the engine reads
// it, so it stays outside the derived-indices / transportTick rules in
// CLAUDE.md. Times are juce::Time::getMillisecondCounterHiRes() milliseconds,
// which the page lines up with its own performance.now() when it asks.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace serpe
{

struct KeptHit
{
    double   ms       = 0.0;   // when it sounded, on getMillisecondCounterHiRes()'s clock
    int      lane     = -1;    // -1 for the mono pattern, 0..5 for a poly lane
    int      note     = 0;     // 0..127
    int      channel  = 1;     // 1..16
    int      velocity = 100;   // 1..127
    bool     accent   = false;
    int      lengthMs = 100;   // how long the note was held, 0..65535
};

class HitMemory
{
public:
    // Two minutes of six busy lanes (six 32nd-note lanes at 160 BPM is ~6 400
    // hits a minute) fit, with room to spare. 16 bytes an entry: 256 KB.
    static constexpr std::size_t kCapacity = 16384;

    /** Audio thread only. Never blocks, never allocates. */
    void remember (const KeptHit& h) noexcept
    {
        const auto n = written.load (std::memory_order_relaxed);
        auto& slot = slots[static_cast<std::size_t> (n % kCapacity)];
        slot.ms.store (toBits (h.ms), std::memory_order_relaxed);
        slot.packed.store (pack (h), std::memory_order_relaxed);
        written.store (n + 1, std::memory_order_release);
    }

    /** Any thread but the audio thread. The hits remembered at or after `sinceMs`, oldest first. */
    std::vector<KeptHit> recall (double sinceMs = 0.0) const
    {
        std::vector<KeptHit> out;
        const auto end = written.load (std::memory_order_acquire);
        const auto begin = end > kCapacity ? end - kCapacity : std::uint64_t { 0 };
        out.reserve (static_cast<std::size_t> (end - begin));
        std::vector<std::uint64_t> order;
        order.reserve (static_cast<std::size_t> (end - begin));
        for (auto i = begin; i < end; ++i)
        {
            const auto& slot = slots[static_cast<std::size_t> (i % kCapacity)];
            KeptHit h = unpack (slot.packed.load (std::memory_order_relaxed));
            h.ms = fromBits (slot.ms.load (std::memory_order_relaxed));
            out.push_back (h);
            order.push_back (i);
        }
        // Entries the writer reached while we copied may be torn: drop them.
        std::atomic_thread_fence (std::memory_order_acquire);
        const auto after = written.load (std::memory_order_relaxed);
        const auto safeFrom = after > kCapacity ? after - kCapacity : std::uint64_t { 0 };
        std::vector<KeptHit> kept;
        kept.reserve (out.size());
        for (std::size_t k = 0; k < out.size(); ++k)
            if (order[k] >= safeFrom && out[k].ms >= sinceMs)
                kept.push_back (out[k]);
        return kept;
    }

    /** How many hits have been remembered since the plugin loaded (the memory keeps the last kCapacity). */
    std::uint64_t count() const noexcept { return written.load (std::memory_order_acquire); }

private:
    struct Slot
    {
        std::atomic<std::uint64_t> ms { 0 };
        std::atomic<std::uint64_t> packed { 0 };
    };

    static std::uint64_t toBits (double d) noexcept   { std::uint64_t u; std::memcpy (&u, &d, sizeof u); return u; }
    static double fromBits (std::uint64_t u) noexcept { double d; std::memcpy (&d, &u, sizeof d); return d; }

    static std::uint64_t clampTo (int v, int lo, int hi) noexcept
    {
        return static_cast<std::uint64_t> (v < lo ? lo : (v > hi ? hi : v));
    }

    // lane+1 (8 bits) | note (8) | channel (8) | velocity (8) | accent (8) | length ms (16)
    static std::uint64_t pack (const KeptHit& h) noexcept
    {
        return  clampTo (h.lane + 1, 0, 255)
             | (clampTo (h.note, 0, 127)      << 8)
             | (clampTo (h.channel, 1, 16)    << 16)
             | (clampTo (h.velocity, 1, 127)  << 24)
             | (std::uint64_t (h.accent ? 1 : 0) << 32)
             | (clampTo (h.lengthMs, 0, 65535) << 40);
    }

    static KeptHit unpack (std::uint64_t p) noexcept
    {
        KeptHit h;
        h.lane     = static_cast<int> (p & 0xff) - 1;
        h.note     = static_cast<int> ((p >> 8) & 0xff);
        h.channel  = static_cast<int> ((p >> 16) & 0xff);
        h.velocity = static_cast<int> ((p >> 24) & 0xff);
        h.accent   = ((p >> 32) & 0xff) != 0;
        h.lengthMs = static_cast<int> ((p >> 40) & 0xffff);
        return h;
    }

    std::array<Slot, kCapacity> slots {};
    std::atomic<std::uint64_t> written { 0 };
};

} // namespace serpe
