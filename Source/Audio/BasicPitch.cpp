#include "BasicPitch.h"

#include <algorithm>
#include <cmath>
#include <tuple>

namespace mc::audio
{
namespace
{
constexpr int windowSamples = 2 * BasicPitch::sampleRate - BasicPitch::hop;   // 43844
constexpr int overlapFrames = 30;
constexpr int overlapSamples = overlapFrames * BasicPitch::hop;                // 7680
constexpr int hopSamples = windowSamples - overlapSamples;                     // 36164
constexpr int framesPerWindow = 172;
constexpr int annotFramesPerWindow = (BasicPitch::sampleRate / BasicPitch::hop) * 2;   // 172 (ANNOT_N_FRAMES)

double besselI0 (double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 50; ++k) { term *= (x / (2 * k)) * (x / (2 * k)); sum += term; if (term < 1e-12 * sum) break; }
    return sum;
}
} // namespace

std::vector<float> resample (const std::vector<float>& in, double fromRate, double toRate)
{
    if (in.empty() || std::abs (fromRate - toRate) < 1e-6) return in;
    const double ratio = toRate / fromRate;
    const size_t outLen = (size_t) std::floor (in.size() * ratio);
    std::vector<float> out (outLen);
    const double cutoff = 0.97 * std::min (1.0, ratio);   // fraction of the input Nyquist
    const int zeros = 32;                                  // sinc zero crossings each side
    const double halfWidth = zeros / cutoff;               // in input samples
    const double beta = 9.0;                               // Kaiser window
    // Kaiser window lookup table (the window is evaluated millions of times)
    constexpr int tableSize = 8192;
    static std::vector<float> table;
    if (table.empty())
    {
        table.resize (tableSize + 1);
        const double i0b = besselI0 (beta);
        for (int k = 0; k <= tableSize; ++k)
        {
            const double r = (double) k / tableSize;
            table[(size_t) k] = (float) (besselI0 (beta * std::sqrt (std::max (0.0, 1.0 - r * r))) / i0b);
        }
    }
    for (size_t n = 0; n < outLen; ++n)
    {
        const double centre = n / ratio;
        const long lo = std::max (0L, (long) std::ceil (centre - halfWidth));
        const long hi = std::min ((long) in.size() - 1, (long) std::floor (centre + halfWidth));
        double acc = 0.0;
        for (long k = lo; k <= hi; ++k)
        {
            const double d = k - centre;
            const double x = d * cutoff;
            const double sinc = std::abs (x) < 1e-9 ? 1.0 : std::sin (M_PI * x) / (M_PI * x);
            const double r = std::abs (d) / halfWidth;
            if (r >= 1.0) continue;
            const double pos = r * tableSize;
            const int i = (int) pos;
            const double w = table[(size_t) i] + (table[(size_t) std::min (i + 1, tableSize)] - table[(size_t) i]) * (pos - i);
            acc += in[(size_t) k] * sinc * w;
        }
        out[n] = (float) (acc * cutoff);
    }
    return out;
}

bool BasicPitch::load (const void* modelData, size_t size)
{
    loaded = graph.load (modelData, size);
    return loaded;
}

Posteriorgram BasicPitch::run (const std::vector<float>& audio22k) const
{
    Posteriorgram pg;
    if (! loaded || audio22k.empty()) return pg;

    std::vector<float> padded ((size_t) overlapSamples / 2, 0.0f);
    padded.insert (padded.end(), audio22k.begin(), audio22k.end());

    std::vector<float> note, onset, contour;
    const int keepFrom = overlapFrames / 2, keepTo = framesPerWindow - overlapFrames / 2;
    for (size_t start = 0; start < padded.size(); start += hopSamples)
    {
        nn::Tensor in;
        in.shape = { 1, windowSamples, 1 };
        in.f.assign ((size_t) windowSamples, 0.0f);
        for (int k = 0; k < windowSamples && start + (size_t) k < padded.size(); ++k) in.f[(size_t) k] = padded[start + (size_t) k];

        const auto outs = graph.run (in);   // outputs: onset, note, contour
        const auto& on = outs[0].f; const auto& nt = outs[1].f; const auto& ct = outs[2].f;
        for (int t = keepFrom; t < keepTo; ++t)
        {
            note.insert (note.end(), nt.begin() + t * 88, nt.begin() + (t + 1) * 88);
            onset.insert (onset.end(), on.begin() + t * 88, on.begin() + (t + 1) * 88);
            contour.insert (contour.end(), ct.begin() + t * 264, ct.begin() + (t + 1) * 264);
        }
    }
    const int framesOriginal = (int) std::floor (audio22k.size() * ((double) (sampleRate / hop) / sampleRate));
    pg.frames = std::min (framesOriginal, (int) (note.size() / 88));
    note.resize ((size_t) pg.frames * 88);
    onset.resize ((size_t) pg.frames * 88);
    contour.resize ((size_t) pg.frames * 264);
    pg.note = std::move (note);
    pg.onset = std::move (onset);
    pg.contour = std::move (contour);
    return pg;
}

double BasicPitch::frameToSeconds (int frame)
{
    const double original = (double) frame * hop / sampleRate;
    const double windowNumber = std::floor ((double) frame / annotFramesPerWindow);
    const double windowOffset = ((double) hop / sampleRate) * (annotFramesPerWindow - (double) windowSamples / hop) + 0.0018;
    return original - windowOffset * windowNumber;
}

std::vector<NoteEvent> BasicPitch::extractNotes (const Posteriorgram& pg, const ExtractSettings& s)
{
    const int T = pg.frames, F = 88;
    std::vector<NoteEvent> events;
    if (T < 3) return events;
    std::vector<float> frames = pg.note, onsets = pg.onset;

    // Inferred onsets: big frame-to-frame rises count as onsets too
    if (s.inferOnsets)
    {
        std::vector<float> diff ((size_t) T * F, 0.0f);
        float maxDiff = 0.0f, maxOnset = 0.0f;
        for (float v : onsets) maxOnset = std::max (maxOnset, v);
        for (int t = 0; t < T; ++t)
            for (int f = 0; f < F; ++f)
            {
                float m = 1e9f;
                for (int n = 1; n <= 2; ++n)
                {
                    const float prev = t - n >= 0 ? frames[(size_t) (t - n) * F + f] : 0.0f;
                    m = std::min (m, frames[(size_t) t * F + f] - prev);
                }
                if (m < 0 || t < 2) m = 0;
                diff[(size_t) t * F + f] = m;
                maxDiff = std::max (maxDiff, m);
            }
        for (size_t k = 0; k < diff.size(); ++k)
        {
            const float d = maxDiff > 0 ? maxOnset * diff[k] / maxDiff : 0.0f;
            onsets[k] = std::max (onsets[k], d);
        }
    }

    // Peaks in time above the onset threshold, processed latest first
    std::vector<std::pair<int, int>> peaks;
    for (int t = 1; t < T - 1; ++t)
        for (int f = 0; f < F; ++f)
        {
            const float v = onsets[(size_t) t * F + f];
            if (v > onsets[(size_t) (t - 1) * F + f] && v > onsets[(size_t) (t + 1) * F + f] && v >= s.onsetThreshold)
                peaks.push_back ({ t, f });
        }
    std::reverse (peaks.begin(), peaks.end());

    std::vector<float> energy = frames;
    auto e = [&] (int t, int f) -> float& { return energy[(size_t) t * F + f]; };
    auto clearAround = [&] (int t, int f) { e (t, f) = 0; if (f < F - 1) e (t, f + 1) = 0; if (f > 0) e (t, f - 1) = 0; };
    std::vector<std::tuple<int, int, int, double>> notes;   // start, end, pitch, amplitude

    for (auto [start, f] : peaks)
    {
        if (start >= T - 1) continue;
        int i = start + 1, k = 0;
        while (i < T - 1 && k < s.energyTolerance) { k = e (i, f) < s.frameThreshold ? k + 1 : 0; ++i; }
        i -= k;
        if (i - start <= s.minNoteFrames) continue;
        for (int t = start; t < i; ++t) clearAround (t, f);
        double amp = 0;
        for (int t = start; t < i; ++t) amp += frames[(size_t) t * F + f];
        notes.push_back ({ start, i, f + 21, amp / (i - start) });
    }

    if (s.melodiaTrick)
    {
        for (;;)
        {
            float best = 0; int bt = 0, bf = 0;
            for (int t = 0; t < T; ++t)
                for (int f = 0; f < F; ++f)
                    if (e (t, f) > best) { best = e (t, f); bt = t; bf = f; }
            if (best <= s.frameThreshold) break;
            e (bt, bf) = 0;
            int i = bt + 1, k = 0;
            while (i < T - 1 && k < s.energyTolerance) { k = e (i, bf) < s.frameThreshold ? k + 1 : 0; clearAround (i, bf); ++i; }
            const int iEnd = i - 1 - k;
            i = bt - 1; k = 0;
            while (i > 0 && k < s.energyTolerance) { k = e (i, bf) < s.frameThreshold ? k + 1 : 0; clearAround (i, bf); --i; }
            const int iStart = i + 1 + k;
            if (iEnd - iStart <= s.minNoteFrames) continue;
            double amp = 0;
            for (int t = iStart; t < iEnd; ++t) amp += frames[(size_t) t * F + bf];
            notes.push_back ({ iStart, iEnd, bf + 21, amp / std::max (1, iEnd - iStart) });
        }
    }

    for (auto& [a, b, p, amp] : notes)
        events.push_back ({ frameToSeconds (a), frameToSeconds (b), p, amp });
    std::sort (events.begin(), events.end(), [] (auto& x, auto& y) { return x.start != y.start ? x.start < y.start : x.pitch < y.pitch; });
    return events;
}
} // namespace mc::audio
