// Keep in the plugin (music-suite docs/SERPE_KEEP.md): the hit memory the engine
// writes on the audio thread, and the writer that puts a take's files where the
// suite looks. Console app; exits non-zero on the first failure.
#include <juce_core/juce_core.h>
#include "../Takes/HitMemory.h"
#include "../Takes/TakeWriter.h"
#include <thread>

static int failures = 0;
static bool near (double a, double b) { return std::abs (a - b) < 1e-9; }
#define CHECK(cond) do { if (! (cond)) { std::fprintf (stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static juce::var file (const juce::String& name, const juce::String& text)
{
    auto* o = new juce::DynamicObject();
    o->setProperty ("name", name);
    o->setProperty ("data", juce::Base64::toBase64 (text.toRawUTF8(), text.getNumBytesAsUTF8()));
    return juce::var (o);
}

static void memoryTests()
{
    serpe::HitMemory mem;
    CHECK (mem.recall().empty());

    serpe::KeptHit h;
    h.ms = 1000.5; h.lane = -1; h.note = 36; h.channel = 1; h.velocity = 102; h.accent = true; h.lengthMs = 125;
    mem.remember (h);
    h.ms = 1250.0; h.lane = 3; h.note = 42; h.channel = 10; h.velocity = 0; h.accent = false; h.lengthMs = 99999;
    mem.remember (h);

    auto got = mem.recall();
    CHECK (got.size() == 2);
    CHECK (near (got[0].ms, 1000.5) && got[0].lane == -1 && got[0].note == 36 && got[0].channel == 1);
    CHECK (got[0].velocity == 102 && got[0].accent && got[0].lengthMs == 125);
    CHECK (got[1].lane == 3 && got[1].note == 42 && got[1].channel == 10);
    CHECK (got[1].velocity == 1);           // clamped into MIDI's 1..127
    CHECK (got[1].lengthMs == 65535);       // clamped into 16 bits
    CHECK (mem.recall (1100.0).size() == 1);

    // Past capacity it keeps the newest, oldest first.
    auto big = std::make_unique<serpe::HitMemory>();
    const int n = (int) serpe::HitMemory::kCapacity + 500;
    for (int i = 0; i < n; ++i) { serpe::KeptHit x; x.ms = i; x.note = i % 128; big->remember (x); }
    auto all = big->recall();
    CHECK (all.size() == serpe::HitMemory::kCapacity);
    CHECK (near (all.front().ms, 500.0) && near (all.back().ms, n - 1));
    CHECK (big->count() == (std::uint64_t) n);

    // A reader while the writer runs never sees a torn entry: ms and note always agree.
    auto live = std::make_unique<serpe::HitMemory>();
    std::atomic<bool> done { false };
    std::thread writer ([&] {
        for (int i = 0; i < 400000; ++i) { serpe::KeptHit x; x.ms = i; x.note = i % 128; x.lengthMs = i % 65536; live->remember (x); }
        done = true;
    });
    bool torn = false;
    while (! done)
        for (const auto& x : live->recall())
            if (x.note != (int) x.ms % 128 || x.lengthMs != (int) x.ms % 65536) torn = true;
    writer.join();
    CHECK (! torn);
}

static void writerTests()
{
    const auto tmp = juce::File::getSpecialLocation (juce::File::tempDirectory).getNonexistentChildFile ("serpe-keep-test", "");
    serpe::takes::takesRootOverride = tmp.getChildFile ("Takes");
    serpe::takes::libraryDirOverride = tmp.getChildFile ("Library");

    const juce::String folder = "2026-12-13 23-00-00 Take 1";
    const juce::String item = "{\"id\":\"abc\",\"kind\":\"clip\",\"payload\":{\"folder\":\"~/Music/MTILT/Takes/Serpe/" + folder + "\"}}";
    juce::Array<juce::var> files {
        file ("Takes/Serpe/" + folder + "/take.json", "{\"title\":\"Take 1\"}"),
        file ("Takes/Serpe/" + folder + "/take.mid", "MThd"),
        file ("Takes/Serpe/" + folder + "/state/patterns.json", "{}"),
        file ("Library/items/abc.json", item),
        file ("Library/items/def.json", "{\"id\":\"def\",\"kind\":\"pattern\"}"),
    };
    auto w = serpe::takes::write (juce::var (files));
    CHECK (w.ok);
    CHECK (w.title == "Take 1" && w.items == 2);
    const auto takeDir = tmp.getChildFile ("Takes/Serpe").getChildFile (folder);
    CHECK (takeDir.getChildFile ("take.mid").loadFileAsString() == "MThd");
    CHECK (takeDir.getChildFile ("state/patterns.json").existsAsFile());
    const auto written = juce::JSON::parse (tmp.getChildFile ("Library/items/abc.json").loadFileAsString());
    CHECK (written["payload"]["folder"].toString() == takeDir.getFullPathName());   // the real folder, in full

    // The same take again: refused, and nothing is replaced.
    auto again = serpe::takes::write (juce::var (files));
    CHECK (! again.ok && again.error.contains ("already"));

    // Names the page never makes are refused before anything is written.
    const juce::String other = "2026-12-13 23-05-00 Take 2";
    juce::Array<juce::var> bad1 { file ("Takes/Serpe/" + other + "/take.json", "{}"), file ("Takes/Serpe/../../evil/take.json", "{}") };
    CHECK (! serpe::takes::write (juce::var (bad1)).ok);
    CHECK (! tmp.getChildFile ("Takes/Serpe").getChildFile (other).exists());
    juce::Array<juce::var> bad2 { file ("Takes/Serpe/" + other + "/take.json", "{}"), file ("Library/items/../x.json", "{}") };
    CHECK (! serpe::takes::write (juce::var (bad2)).ok);
    juce::Array<juce::var> bad3 { file ("Takes/Serpe/" + other + "/run.sh", "x") };
    CHECK (! serpe::takes::write (juce::var (bad3)).ok);
    juce::Array<juce::var> bad4 { file ("Takes/Serpe/" + other + "/take.json", "{}"), file ("Takes/Serpe/x/take.json", "{}") };
    CHECK (! serpe::takes::write (juce::var (bad4)).ok);
    // An item that would replace one already there: refused, the take folder not made.
    juce::Array<juce::var> bad5 { file ("Takes/Serpe/" + other + "/take.json", "{}"), file ("Library/items/abc.json", "{}") };
    CHECK (! serpe::takes::write (juce::var (bad5)).ok);
    CHECK (! tmp.getChildFile ("Takes/Serpe").getChildFile (other).exists());
    CHECK (! serpe::takes::write (juce::var()).ok);

    tmp.deleteRecursively();
}

int main()
{
    memoryTests();
    writerTests();
    if (failures) { std::fprintf (stderr, "%d keep test(s) failed\n", failures); return 1; }
    std::printf ("Keep tests passed\n");
    return 0;
}
