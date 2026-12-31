#pragma once

#include "Instrument.h"
#include "Articulations.h"
#include "EngineSettings.h"
#include <functional>
#include <vector>

namespace ivi
{

struct ExportOptions
{
    juce::File parentFolder;                  // a sub-folder named after the instrument is created here
    juce::String instrumentName = "Instrument";
    std::vector<Articulation> articulations { Articulation::Sustain };
    double sampleRate = 48000.0;
    int bitDepth = 24;
    float holdSeconds = 2.5f;                 // how long a pizzicato is held before release
    float loopSeconds = 1.5f;                 // the part of a held note that repeats while its key is down
};

/** One zone rendered. A note that holds has a loop: play up to loopEnd (exclusive), go
    back to loopStart, for as long as the key is down. loopEnd is 0 when it has none. */
struct RenderedZone
{
    juce::AudioBuffer<float> audio;
    int loopStart = 0, loopEnd = 0;
};

struct ExportResult
{
    bool ok = false;
    juce::String message;
    int filesWritten = 0;
    int clippedFiles = 0;
    juce::File sfzFile;
};

/** Bakes every zone (key x layer x round robin x articulation) to WAV files plus
    an SFZ mapping, so the generated library also works in any SFZ sampler. Built in a
    folder of its own and given its name only once it is whole: a library already there
    is never touched (the new one is numbered), and a stopped export leaves nothing. */
struct MultisampleExporter
{
    using Progress = std::function<bool (float)>;   // return false to cancel

    static ExportResult exportSfz (const Instrument& instrument, const EngineSettings& settings,
                                   const ExportOptions& options, const Progress& progress = {});

    /** Renders one zone offline (also used by the tests). */
    /** Legato glides between the notes played, which samples can't: it is live only. */
    static bool canExport (Articulation a) noexcept { return a != Articulation::Legato; }
    static juce::String legatoRefusal();

    /** One zone as it is exported: held notes with a seamless loop, ones that die away in full. */
    static RenderedZone renderForExport (const Instrument& instrument, const EngineSettings& settings,
                                         int key, int layer, int rr, Articulation art, const ExportOptions& options);

    static juce::AudioBuffer<float> renderZone (const Instrument& instrument, const EngineSettings& settings,
                                                int key, int layer, int rr, Articulation art,
                                                double sampleRate, float holdSeconds);
};

} // namespace ivi
