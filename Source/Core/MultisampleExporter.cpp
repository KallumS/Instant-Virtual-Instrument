#include "MultisampleExporter.h"
#include "ResynthVoice.h"
#include <cmath>
#include <memory>
#include <tuple>

namespace ivi
{

juce::AudioBuffer<float> MultisampleExporter::renderZone (const Instrument& inst, const EngineSettings& settingsIn,
                                                          int key, int layer, int rr, Articulation art,
                                                          double sampleRate, float holdSeconds)
{
    auto s = settingsIn;
    s.width = 0.0f;
    s.velocityBlend = false;

    auto voice = std::make_unique<ResynthVoice>();
    voice->prepare (sampleRate);

    ResynthVoice::StartParams p;
    p.instrument = &inst;
    p.note = key;
    // a single-layer instrument plays at the source's own dynamic
    const float dyn = inst.settings.numLayers <= 1 ? s.sourceDynamic : inst.layerCentre (layer);
    p.velocity = dyn;
    p.forcedDynamic = dyn;
    p.roundRobin = rr;
    p.articulation = art;
    voice->start (p, s, 1.0f);

    const int block = 256;
    const int holdSamples = (int) (holdSeconds * sampleRate);
    const int maxSamples = (int) ((holdSeconds + 2.0 * s.releaseMs * 0.001 + 1.0) * sampleRate);
    const int capSamples = std::min (maxSamples, (int) (20.0 * sampleRate));

    juce::AudioBuffer<float> stereo (2, capSamples);
    stereo.clear();

    int pos = 0;
    bool releasedYet = false;
    while (pos < capSamples && voice->isActive())
    {
        const int n = std::min (block, capSamples - pos);
        if (! releasedYet && pos + n > holdSamples)
        {
            const int pre = holdSamples - pos;
            if (pre > 0)
                voice->render (stereo.getWritePointer (0, pos), stereo.getWritePointer (1, pos), pre, s, 1.0f, 0.0f);
            voice->release();
            releasedYet = true;
            if (pre > 0) { pos += pre; continue; }
        }
        voice->render (stereo.getWritePointer (0, pos), stereo.getWritePointer (1, pos), n, s, 1.0f, 0.0f);
        pos += n;
    }

    // trim the silent tail
    int len = pos;
    const auto* l = stereo.getReadPointer (0);
    while (len > 1 && std::abs (l[len - 1]) < 1.0e-5f)
        --len;
    len = std::max (len, std::min (pos, (int) (0.01 * sampleRate)));

    juce::AudioBuffer<float> mono (1, std::max (1, len));
    const float g = juce::Decibels::decibelsToGain (s.masterGainDb);
    for (int i = 0; i < len; ++i)
        mono.setSample (0, i, l[i] * g);
    return mono;
}

namespace
{
    /** Seconds until an articulation has settled into the sound it holds. */
    float settleSeconds (Articulation a)
    {
        switch (a)
        {
            case Articulation::Swell:      return 1.9f;
            case Articulation::Marcato:
            case Articulation::Fortepiano: return 0.9f;
            default:                       return 0.5f;
        }
    }

    /** Makes a seamless loop near the end of x: the loop's end is put where the wave best
        matches the one before its start, then the two are crossfaded. Returns loopStart, loopEnd. */
    std::pair<int, int> makeLoop (std::vector<float>& x, int loopStart, int shortest, int longest, int fade)
    {
        // how alike x is just before loopStart and just before loopStart + length
        constexpr int stride = 4;
        auto likeness = [&] (int length)
        {
            double ab = 0, aa = 0, bb = 0;
            for (int i = -fade; i < 0; i += stride)
            {
                const double a = x[(size_t) (loopStart + i)], b = x[(size_t) (loopStart + length + i)];
                ab += a * b; aa += a * a; bb += b * b;
            }
            return aa > 0 && bb > 0 ? ab / std::sqrt (aa * bb) : 0.0;
        };
        int length = longest;
        double best = -2.0;
        for (int n = shortest; n <= longest; ++n)
            if (const double r = likeness (n); r > best) { best = r; length = n; }

        // the crossfade keeps its level however alike the two are
        const double r = juce::jlimit (0.0, 1.0, best);
        const int end = loopStart + length;
        for (int i = 0; i < fade; ++i)
        {
            const double in = (i + 1.0) / fade, out = 1.0 - in;
            const double g = 1.0 / std::sqrt (in * in + out * out + 2.0 * r * in * out);
            auto& to = x[(size_t) (end - fade + i)];
            to = (float) (g * (out * to + in * x[(size_t) (loopStart - fade + i)]));
        }
        return { loopStart, end };
    }
}

RenderedZone MultisampleExporter::renderForExport (const Instrument& inst, const EngineSettings& settingsIn,
                                                   int key, int layer, int rr, Articulation art, const ExportOptions& opt)
{
    RenderedZone zone;
    if (isOneShot (art) || art == Articulation::Pizzicato)
    {
        zone.audio = renderZone (inst, settingsIn, key, layer, rr, art, opt.sampleRate, opt.holdSeconds);
        return zone;
    }

    auto s = settingsIn;
    s.width = 0.0f;
    s.velocityBlend = false;
    const double sr = opt.sampleRate;

    auto voice = std::make_unique<ResynthVoice>();
    voice->prepare (sr);
    ResynthVoice::StartParams p;
    p.instrument = &inst;
    p.note = key;
    p.velocity = p.forcedDynamic = inst.settings.numLayers <= 1 ? s.sourceDynamic : inst.layerCentre (layer);
    p.roundRobin = rr;
    p.articulation = art;
    voice->start (p, s, 1.0f);

    // held until it has settled and gone into the source's loop, then for the loop;
    // a note that dies away by itself, until it has (the source is 30 seconds at most)
    const int block = 256, fade = (int) (0.06 * sr);
    const int settled = std::max (fade, (int) ((settleSeconds (art) + s.attackMs * 0.001) * sr));
    const int shortest = std::max (fade, (int) (opt.loopSeconds * sr)), longest = shortest + (int) (0.2 * sr);
    const int cap = (int) (40.0 * sr);
    std::vector<float> x, left ((size_t) block), right ((size_t) block);
    int loopStart = -1;
    while (voice->isActive() && (int) x.size() < cap && (loopStart < 0 || (int) x.size() < loopStart + longest))
    {
        std::fill (left.begin(), left.end(), 0.0f);
        std::fill (right.begin(), right.end(), 0.0f);
        voice->render (left.data(), right.data(), block, s, 1.0f, 0.0f);
        x.insert (x.end(), left.begin(), left.end());
        if (loopStart < 0 && voice->isLooping() && (int) x.size() >= settled)
            loopStart = (int) x.size();
    }

    if (loopStart >= 0 && (int) x.size() >= loopStart + longest)
    {
        std::tie (zone.loopStart, zone.loopEnd) = makeLoop (x, loopStart, shortest, longest, fade);
        // a little of the loop's start again after its end, for players that read ahead to interpolate
        x.resize ((size_t) zone.loopEnd);
        for (int i = 0; i < 64; ++i)
            x.push_back (x[(size_t) (zone.loopStart + i)]);
    }
    else
    {
        while (x.size() > 1 && std::abs (x.back()) < 1.0e-5f)
            x.pop_back();
    }

    zone.audio.setSize (1, std::max (1, (int) x.size()));
    zone.audio.clear();
    const float g = juce::Decibels::decibelsToGain (s.masterGainDb);
    for (int i = 0; i < (int) x.size(); ++i)
        zone.audio.setSample (0, i, x[(size_t) i] * g);
    return zone;
}

namespace
{
    juce::String u (const char* utf8) { return juce::String::fromUTF8 (utf8); }
    juce::String quoted (const juce::String& s) { return u ("“") + s + u ("”"); }
    juce::String noteName (int key) { return juce::MidiMessage::getMidiNoteName (key, true, true, 4); }

    juce::String safeName (juce::String s)
    {
        s = s.trim();
        auto r = s.retainCharacters ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_ ").replaceCharacter (' ', '_');
        return r.isEmpty() ? juce::String ("Instrument") : r;
    }
}

juce::String MultisampleExporter::legatoRefusal()
{
    return u ("Legato can’t be exported: an SFZ can’t glide from note to note. Choose another articulation, then export again.");
}

ExportResult MultisampleExporter::exportSfz (const Instrument& inst, const EngineSettings& settings,
                                             const ExportOptions& opt, const Progress& progress)
{
    ExportResult result;
    const auto name = safeName (opt.instrumentName);

    std::vector<Articulation> arts;
    for (auto a : opt.articulations)
        if (canExport (a))
            arts.push_back (a);
    const bool legatoLeftOut = arts.size() < opt.articulations.size();
    if (arts.empty())
    {
        result.message = legatoRefusal();
        return result;
    }

    // built under a name of its own, thrown away unless it's finished
    auto building = opt.parentFolder.getChildFile (name + "_exporting");
    for (int n = 2; building.exists(); ++n)
        building = opt.parentFolder.getChildFile (name + "_exporting_" + juce::String (n));
    struct Discard
    {
        const juce::File& folder;
        ~Discard() { folder.deleteRecursively(); }   // nothing there once it has its own name
    } discard { building };
    auto samples = building.getChildFile ("samples");
    if (! samples.createDirectory())
    {
        result.message = u ("Couldn’t create ") + quoted (samples.getFullPathName()) + ". Choose another folder.";
        return result;
    }

    const auto& bs = inst.settings;
    const int total = inst.numKeys() * bs.numLayers * bs.numRoundRobins * (int) arts.size();
    int done = 0;

    juce::WavAudioFormat wav;
    juce::String sfz;
    sfz << "// " << opt.instrumentName << " - generated by Instant Virtual Instrument\n"
        << "// " << inst.numKeys() << " keys x " << bs.numLayers << " dynamic layers x "
        << bs.numRoundRobins << " round robins x " << (int) arts.size() << " articulation(s)\n\n"
        << "<control>\ndefault_path=samples/\n\n<global>\namp_veltrack=0\n\n";

    const bool multiArt = arts.size() > 1;
    for (size_t ai = 0; ai < arts.size(); ++ai)
    {
        const auto art = arts[ai];
        const auto artName = articulationName (art);
        sfz << "// ---- " << artName << "\n<master>\n";
        if (multiArt)
        {
            sfz << "sw_lokey=" << settings.keyswitchBase << " sw_hikey=" << (settings.keyswitchBase + kNumArticulations - 1)
                << " sw_last=" << (settings.keyswitchBase + (int) art);
            if (ai == 0)
                sfz << " sw_default=" << (settings.keyswitchBase + (int) art);
            sfz << "\n";
        }
        if (isOneShot (art) || art == Articulation::Pizzicato)
            sfz << "loop_mode=one_shot\n";
        else
            sfz << "ampeg_release=" << juce::String (settings.releaseMs * 0.001f, 3) << "\n";

        for (int layer = 0; layer < bs.numLayers; ++layer)
        {
            const int lovel = layer == 0 ? 1 : (int) std::ceil (layer * 127.0 / bs.numLayers);
            const int hivel = layer == bs.numLayers - 1 ? 127 : (int) std::ceil ((layer + 1) * 127.0 / bs.numLayers) - 1;

            for (int rr = 0; rr < bs.numRoundRobins; ++rr)
            {
                sfz << "<group> lovel=" << lovel << " hivel=" << hivel;
                if (bs.numRoundRobins > 1)
                    sfz << " seq_length=" << bs.numRoundRobins << " seq_position=" << (rr + 1);
                sfz << "\n";

                for (int key = bs.lowKey; key <= bs.highKey; ++key)
                {
                    if (progress && ! progress ((float) done / (float) total))
                    {
                        result.message = "Export stopped. Nothing was kept.";
                        return result;
                    }

                    const auto zone = renderForExport (inst, settings, key, layer, rr, art, opt);
                    const auto& audio = zone.audio;
                    if (audio.getMagnitude (0, 0, audio.getNumSamples()) > 1.0f)
                        ++result.clippedFiles;

                    const auto fileName = name + "_" + artName + "_" + juce::String (key).paddedLeft ('0', 3) + "_"
                                        + noteName (key).replace ("#", "s") + "_L" + juce::String (layer + 1)
                                        + "_RR" + juce::String (rr + 1) + ".wav";
                    auto file = samples.getChildFile (fileName);
                    std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
                    if (stream == nullptr)
                    {
                        result.message = u ("Couldn’t write ") + quoted (file.getFullPathName()) + ". Check the disk has room, or choose another folder.";
                        return result;
                    }
                    auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions{}
                                                                  .withSampleRate (opt.sampleRate)
                                                                  .withNumChannels (1)
                                                                  .withBitsPerSample (opt.bitDepth));
                    if (writer == nullptr)
                    {
                        result.message = u ("Couldn’t write WAV files at this sample rate. Export again from a project at 44.1 or 48 kHz.");
                        return result;
                    }
                    const bool wrote = writer->writeFromAudioSampleBuffer (audio, 0, audio.getNumSamples());
                    writer.reset();   // finishes the file
                    if (! wrote || file.getSize() < (juce::int64) audio.getNumSamples() * (opt.bitDepth / 8))
                    {
                        result.message = u ("Couldn’t write ") + quoted (file.getFileName()) + ". Check the disk has room, or choose another folder.";
                        return result;
                    }

                    sfz << "<region> sample=" << fileName << " key=" << key << " pitch_keycenter=" << key;
                    if (zone.loopEnd > 0)   // SFZ's loop_end is the last sample played
                        sfz << " loop_mode=loop_continuous loop_start=" << zone.loopStart << " loop_end=" << (zone.loopEnd - 1);
                    sfz << "\n";
                    ++result.filesWritten;
                    ++done;
                }
            }
        }
        sfz << "\n";
    }

    if (! building.getChildFile (name + ".sfz").replaceWithText (sfz))
    {
        result.message = u ("Couldn’t write ") + quoted (name + ".sfz") + ". Check the disk has room, or choose another folder.";
        return result;
    }

    // whole: it takes its name, or the next free one beside a library already there
    auto root = opt.parentFolder.getChildFile (name);
    for (int n = 2; root.exists(); ++n)
        root = opt.parentFolder.getChildFile (name + "_" + juce::String (n));
    if (! building.moveFileTo (root))
    {
        result.message = u ("Couldn’t create ") + quoted (root.getFullPathName()) + ". Choose another folder.";
        return result;
    }
    result.sfzFile = root.getChildFile (name + ".sfz");

    result.ok = true;
    result.message = "Exported " + juce::String (result.filesWritten) + " samples and " + quoted (result.sfzFile.getFileName())
                   + " to " + quoted (root.getFullPathName()) + ". Open the .sfz in any SFZ player.";
    if (legatoLeftOut)
        result.message << u (" Legato is left out: an SFZ can’t glide from note to note.");
    if (result.clippedFiles > 0)
        result.message << " " << result.clippedFiles << u (" of them clip — lower Gain and export again.");
    if (progress)
        progress (1.0f);
    return result;
}

} // namespace ivi
