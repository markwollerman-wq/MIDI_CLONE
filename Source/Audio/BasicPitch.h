#pragma once
// Spotify's Basic Pitch (Apache-2.0, https://github.com/spotify/basic-pitch) running on
// MIDI Clone's built-in graph runner. Matches the reference Python pipeline: 22,050 Hz
// mono audio, 2-second windows with a 30-frame overlap, and the same note extraction.

#include <vector>
#include "MiniOnnx.h"

namespace mc::audio
{
struct Posteriorgram
{
    int frames = 0;
    std::vector<float> note, onset;   // frames x 88 (MIDI 21..108)
    std::vector<float> contour;       // frames x 264 (1/3 semitone)
    float noteAt (int t, int p) const  { return note[(size_t) t * 88 + (size_t) p]; }
    float onsetAt (int t, int p) const { return onset[(size_t) t * 88 + (size_t) p]; }
};

struct NoteEvent
{
    double start = 0, end = 0;   // seconds
    int pitch = 60;              // MIDI
    double amplitude = 0;        // 0..1
};

struct ExtractSettings
{
    float onsetThreshold = 0.5f;
    float frameThreshold = 0.3f;
    int minNoteFrames = 11;      // ~128 ms
    bool inferOnsets = true;
    bool melodiaTrick = true;
    int energyTolerance = 11;
};

class BasicPitch
{
public:
    static constexpr int sampleRate = 22050;
    static constexpr int hop = 256;

    bool load (const void* modelData, size_t size);
    bool isLoaded() const { return loaded; }

    // audio must be mono at 22,050 Hz
    Posteriorgram run (const std::vector<float>& audio22k) const;
    static std::vector<NoteEvent> extractNotes (const Posteriorgram& pg, const ExtractSettings& s);
    static double frameToSeconds (int frame);

private:
    nn::Graph graph;
    bool loaded = false;
};

// High-quality windowed-sinc resampling (any rate -> any rate)
std::vector<float> resample (const std::vector<float>& in, double fromRate, double toRate);
} // namespace mc::audio
