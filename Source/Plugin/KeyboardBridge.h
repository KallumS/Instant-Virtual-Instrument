#pragma once

#include <juce_audio_utils/juce_audio_utils.h>
#include <array>
#include <atomic>

/** The on-screen keyboard and the audio thread, without a lock between them.

    JUCE's MidiKeyboardState locks, so it belongs to the window alone (message thread).
    What is clicked there goes to the audio thread through a fixed queue; what the host
    plays comes back as one atomic word a key, which showPlayed() draws on the keyboard. */
class KeyboardBridge : private juce::MidiKeyboardState::Listener
{
public:
    KeyboardBridge()           { state.addListener (this); merged.ensureSize (mergedBytes); }
    ~KeyboardBridge() override { state.removeListener (this); }

    // ---- message thread ----------------------------------------------------
    juce::MidiKeyboardState state;

    /** Lights the keys the host has pressed since, and lets go of those it has released. */
    void showPlayed()
    {
        const juce::ScopedValueSetter<bool> quiet (showing, true);
        for (int note = 0; note < 128; ++note)
        {
            const auto now = held[(size_t) note].load();
            const auto changed = (uint16_t) (now ^ shown[(size_t) note]);
            shown[(size_t) note] = now;
            for (int c = 0; changed != 0 && c < 16; ++c)
                if ((changed >> c) & 1)
                {
                    if ((now >> c) & 1) state.noteOn (c + 1, note, 1.0f);
                    else                state.noteOff (c + 1, note, 0.0f);
                }
        }
    }

    // ---- audio thread ------------------------------------------------------
    /** The host's MIDI with the clicks since the last block added, as far apart as they were
        made. Never allocates: with more than fits, the clicks wait for the next block. */
    const juce::MidiBuffer& addClicks (const juce::MidiBuffer& midi, int numSamples) noexcept
    {
        for (const auto m : midi)
            note (m.data, m.numBytes);

        const int ready = clicks.getNumReady();
        if (ready == 0 || numSamples <= 0 || midi.data.size() + ready * bytesPerClick > mergedBytes)
            return midi;

        merged.clear();
        merged.addEvents (midi, 0, -1, 0);
        int s1, n1, s2, n2;
        clicks.prepareToRead (ready, s1, n1, s2, n2);
        auto at = [&] (int i) -> const Click& { return queue[(size_t) (i < n1 ? s1 + i : s2 + i - n1)]; };
        const auto last = at (ready - 1).time;
        auto age = [&] (int i) { return juce::jlimit (0, 500, (int) (last - at (i).time)); };
        const int span = age (0) + 1;
        for (int i = 0; i < ready; ++i)
            merged.addEvent (at (i).bytes, 3, juce::jlimit (0, numSamples - 1, (span - 1 - age (i)) * numSamples / span));
        clicks.finishedRead (ready);
        return merged;
    }

private:
    struct Click { juce::uint8 bytes[3]; juce::uint32 time; };
    static constexpr int numClicks = 512, bytesPerClick = 16, mergedBytes = 65536;

    void handleNoteOn (juce::MidiKeyboardState*, int channel, int n, float velocity) override
    {
        push (juce::MidiMessage::noteOn (channel, n, velocity));
    }
    void handleNoteOff (juce::MidiKeyboardState*, int channel, int n, float) override
    {
        push (juce::MidiMessage::noteOff (channel, n));
    }
    void push (const juce::MidiMessage& m)
    {
        if (showing)
            return;   // the host's own note, being drawn
        const auto* d = m.getRawData();
        const auto scope = clicks.write (1);
        scope.forEach ([&] (int i) { queue[(size_t) i] = { { d[0], d[1], d[2] }, juce::Time::getMillisecondCounter() }; });
    }
    void note (const juce::uint8* d, int size) noexcept
    {
        if (size < 3)
            return;
        const int status = d[0] & 0xf0;
        const auto bit = (uint16_t) (1u << (d[0] & 0x0f));
        auto& key = held[(size_t) (d[1] & 0x7f)];
        if (status == 0x90 && d[2] != 0)             key.fetch_or (bit);
        else if (status == 0x80 || status == 0x90)   key.fetch_and ((uint16_t) ~bit);
        else if (status == 0xb0 && (d[1] == 120 || d[1] == 123))
            for (auto& h : held)
                h.fetch_and ((uint16_t) ~bit);
    }

    juce::AbstractFifo clicks { numClicks };
    std::array<Click, numClicks> queue {};
    juce::MidiBuffer merged;
    std::array<std::atomic<uint16_t>, 128> held {};   // a bit for each channel
    std::array<uint16_t, 128> shown {};
    bool showing = false;
};
