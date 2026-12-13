#pragma once
// TakeWriter: where Keep's files land when Serpe runs as a plugin.
//
// The page builds a take exactly as the web version does (apps/serpe/engine/
// keep.js, keepTake): take.json, take.mid and state/patterns.json for the take's
// folder, and one library item per file for the suite library (the take, then
// one pattern item per UPI it played). A web page can only hand those over as a
// zip; in the plugin the page sends them over the bridge and this writes them
// where the rest of the suite looks:
//
//   the take      <Music>/MTILT/Takes/Serpe/<date time> Take N/   (iOS: <Documents>/MTILT/Takes/Serpe/...)
//   the items     the Enkerli suite library's items/ folder (libraryDir below)
//
// The names come from the page, so nothing is trusted: a name must be one of the
// few the page makes, the take folder must be new, and an item never replaces a
// file. Everything is checked before anything is written. Not for the audio
// thread.
#include <juce_core/juce_core.h>
#include <algorithm>
#include <vector>

namespace serpe::takes
{

inline juce::File takesRootOverride;     // tests write somewhere else
inline juce::File libraryDirOverride;

/** <Music>/MTILT/Takes/Serpe (it may not exist yet). */
inline juce::File serpeTakesDir()
{
    if (takesRootOverride != juce::File()) return takesRootOverride.getChildFile ("Serpe");
   #if JUCE_IOS
    const auto base = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory);
   #else
    const auto base = juce::File::getSpecialLocation (juce::File::userMusicDirectory);
   #endif
    return base.getChildFile ("MTILT").getChildFile ("Takes").getChildFile ("Serpe");
}

inline juce::String env (const char* name) { return juce::SystemStats::getEnvironmentVariable (name, {}); }

/** The Enkerli suite library folder, found as Vane's and GloriArp's SuiteLibrary find it
 *  (music-suite docs/LIBRARY_SPEC.md §3). An invalid File when no home is known. */
inline juce::File libraryDir()
{
    if (libraryDirOverride != juce::File()) return libraryDirOverride;
    const auto over = env ("ENKERLI_LIBRARY_DIR");
    if (over.isNotEmpty() && juce::File::isAbsolutePath (over)) return juce::File (over);
   #if JUCE_WINDOWS
    const auto appdata = env ("APPDATA");
    return appdata.isEmpty() ? juce::File() : juce::File (appdata).getChildFile ("Enkerli").getChildFile ("Library");
   #elif JUCE_MAC || JUCE_IOS
    const auto home = env ("HOME");
    return home.isEmpty() ? juce::File() : juce::File (home).getChildFile ("Library/Application Support/Enkerli/Library");
   #else
    const auto xdg = env ("XDG_DATA_HOME");
    if (xdg.isNotEmpty() && juce::File::isAbsolutePath (xdg)) return juce::File (xdg).getChildFile ("enkerli").getChildFile ("library");
    const auto home = env ("HOME");
    return home.isEmpty() ? juce::File() : juce::File (home).getChildFile (".local/share/enkerli/library");
   #endif
}

/** The suite's rule for an item's file name: letters, digits, '.', '-', '_', ending in .json, no leading dot. */
inline bool safeItemName (const juce::String& name)
{
    if (name.length() < 6 || name.length() > 120 || name.startsWithChar ('.') || ! name.endsWith (".json") || name.contains (".."))
        return false;
    return name.containsOnly ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_");
}

/** A take folder's name as keep.js makes it ("2026-12-13 17-40-05 Take 3"): plain characters only. */
inline bool safeFolderName (const juce::String& name)
{
    if (name.isEmpty() || name.length() > 100 || name.startsWithChar ('.') || name.startsWithChar (' ')
        || name.endsWithChar (' ') || name.endsWithChar ('.') || name.contains (".."))
        return false;
    return name.containsOnly ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 .-_()");
}

/** The files a take's folder may hold, as keep.js names them. */
inline bool knownTakeFile (const juce::String& rest)
{
    return rest == "take.json" || rest == "take.mid" || rest == "state/patterns.json";
}

struct Written
{
    bool ok = false;
    juce::String error;
    juce::File folder;
    juce::String title;
    int items = 0;
};

/** Writes what the page sent: an array of { name, data } where data is the file's bytes in base64,
 *  and name is "Takes/Serpe/<folder>/<file>" or "Library/items/<file>.json". All or nothing:
 *  every name is checked, and every file decoded, before the first one is written. */
inline Written write (const juce::var& files)
{
    Written w;
    const auto* arr = files.getArray();
    if (arr == nullptr || arr->isEmpty() || arr->size() > 64) { w.error = "nothing to keep"; return w; }

    struct One { bool item; juce::String rest; juce::MemoryBlock bytes; };
    std::vector<One> plan;
    juce::String folderName;
    size_t total = 0;
    const juce::String takesPrefix = "Takes/Serpe/", itemsPrefix = "Library/items/";

    for (const auto& f : *arr)
    {
        const auto name = f.getProperty ("name", "").toString();
        One one;
        if (name.startsWith (takesPrefix))
        {
            const auto tail = name.substring (takesPrefix.length());
            const auto folder = tail.upToFirstOccurrenceOf ("/", false, false);
            one.item = false;
            one.rest = tail.fromFirstOccurrenceOf ("/", false, false);
            if (! safeFolderName (folder) || ! knownTakeFile (one.rest)) { w.error = "not a take file: " + name; return w; }
            if (folderName.isNotEmpty() && folder != folderName) { w.error = "one take at a time"; return w; }
            folderName = folder;
        }
        else if (name.startsWith (itemsPrefix))
        {
            one.item = true;
            one.rest = name.substring (itemsPrefix.length());
            if (! safeItemName (one.rest)) { w.error = "not a library file name: " + name; return w; }
        }
        else { w.error = "not a take file: " + name; return w; }

        juce::MemoryOutputStream out (one.bytes, false);
        if (! juce::Base64::convertFromBase64 (out, f.getProperty ("data", "").toString())) { w.error = "could not read " + name; return w; }
        out.flush();
        total += one.bytes.getSize();
        if (total > 32 * 1024 * 1024) { w.error = "the take is too big to keep"; return w; }
        plan.push_back (std::move (one));
    }
    if (folderName.isEmpty()) { w.error = "no take folder"; return w; }

    const auto folder = serpeTakesDir().getChildFile (folderName);
    if (folder.exists()) { w.error = "there is already a take named " + folderName; return w; }
    const auto items = libraryDir() == juce::File() ? juce::File() : libraryDir().getChildFile ("items");
    for (const auto& one : plan)
        if (one.item && (items == juce::File() || items.getChildFile (one.rest).exists()))
        {
            w.error = items == juce::File() ? "no home folder to keep the library in" : "the library already has " + one.rest;
            return w;
        }

    if (! folder.getChildFile ("state").createDirectory()) { w.error = "could not make " + folder.getFullPathName(); return w; }
    if (std::any_of (plan.begin(), plan.end(), [] (const One& o) { return o.item; }) && ! items.createDirectory())
    { w.error = "could not make " + items.getFullPathName(); return w; }

    // keep.js says where the take is the way a page can, "~/Music/MTILT/Takes/Serpe/<folder>": here the
    // real folder is known, so the items say it in full, as Vane's items do.
    // The take's own files first, then the items that point at it.
    std::stable_partition (plan.begin(), plan.end(), [] (const One& o) { return ! o.item; });

    const auto tildeFolder = "~/Music/MTILT/Takes/Serpe/" + folderName;
    for (auto& one : plan)
    {
        if (one.item)
        {
            auto parsed = juce::JSON::parse (one.bytes.toString());
            if (auto* payload = parsed.getProperty ("payload", {}).getDynamicObject())
                if (payload->getProperty ("folder").toString() == tildeFolder)
                {
                    payload->setProperty ("folder", folder.getFullPathName());
                    one.bytes.reset();
                    const auto text = juce::JSON::toString (parsed) + "\n";
                    one.bytes.append (text.toRawUTF8(), text.getNumBytesAsUTF8());
                }
            if (! items.getChildFile (one.rest).replaceWithData (one.bytes.getData(), one.bytes.getSize()))
            { w.error = "could not write " + one.rest; return w; }
            ++w.items;
        }
        else
        {
            if (one.rest == "take.json")
                w.title = juce::JSON::parse (one.bytes.toString()).getProperty ("title", "").toString();
            if (! folder.getChildFile (one.rest).replaceWithData (one.bytes.getData(), one.bytes.getSize()))
            { w.error = "could not write " + one.rest; return w; }
        }
    }
    w.ok = true;
    w.folder = folder;
    return w;
}

} // namespace serpe::takes
