#pragma once
// Audio loop -> MIDI for MIDI Clone.
// Core: Spotify's Basic Pitch note model. On top: precise hit detection locked to the
// loop's tempo, a screech / hoover mode (follows the pitch movement and anchors it to
// the root note), ghost-note and fragment clean-up, loop voting across repeated bars,
// and grid snapping. Plain C++ (no JUCE).

#include <string>
#include <vector>
#include "../Engine.h"
#include "BasicPitch.h"

namespace mc::audio
{
enum class SoundKind { automatic = 0, clean = 1, screech = 2, chords = 3 };

struct ConvertSettings
{
    double bpm = 0.0;            // the loop's tempo if known (0 = file name, then work it out)
    double hostBpm = 0.0;        // the project tempo, used when it fits the loop's length
    int beatsPerBar = 4;
    SoundKind kind = SoundKind::automatic;
    int rootPitchClass = -1;     // -1 = from the file name, otherwise work it out
    float sensitivity = 0.5f;    // 0..1: higher finds more (quieter / shorter) notes
    bool strictGrid = true;      // snap starts to 16ths and ends to 32nds
    std::string fileName;
};

struct ConvertResult
{
    bool ok = false;
    std::string message;

    std::vector<Note> notes;          // in beats from the loop start
    std::vector<float> confidence;    // 0..1 per note
    double bpm = 120.0;
    std::string bpmSource;            // "file name", "loop length", "project", "you"
    int bars = 1;
    double lengthBeats = 4.0;
    int rootPitchClass = -1;
    std::string rootSource;           // "file name", "you", "the sound (check it)"
    SoundKind kind = SoundKind::clean;
    std::string kindReason;
    std::vector<float> waveform;      // peak level across the loop (0..1), for display
    int lowConfidence = 0;
};

class AudioToMidi
{
public:
    bool load (const void* modelData, size_t size) { return model.load (modelData, size); }
    bool isLoaded() const { return model.isLoaded(); }
    ConvertResult convert (const std::vector<float>& mono, double sampleRate, const ConvertSettings& s) const;

private:
    BasicPitch model;
};

// File-name helpers ("RY_KORTEX_SCREECH_LOOP_022_G_160bpm.wav" -> G, 160)
int rootFromFileName (const std::string& name);
double bpmFromFileName (const std::string& name);
const char* soundKindName (SoundKind k);
} // namespace mc::audio
