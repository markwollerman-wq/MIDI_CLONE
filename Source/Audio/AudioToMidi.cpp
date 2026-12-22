#include "AudioToMidi.h"
#include "../Keys.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <complex>
#include <map>
#include <numeric>
#include <regex>
#include <set>

namespace mc::audio
{
namespace
{
using cpx = std::complex<double>;
bool keepAllOnsetsForDebug = false;

void fft (std::vector<cpx>& a)
{
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap (a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2 * M_PI / (double) len;
        const cpx wl (std::cos (ang), std::sin (ang));
        for (size_t i = 0; i < n; i += len)
        {
            cpx w (1);
            for (size_t j = 0; j < len / 2; ++j)
            {
                const cpx u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// Magnitude spectrogram (Hann window). Returns frames x (size/2+1).
std::vector<std::vector<float>> spectrogram (const std::vector<float>& x, int size, int hop)
{
    std::vector<std::vector<float>> out;
    std::vector<double> win ((size_t) size);
    for (int k = 0; k < size; ++k) win[(size_t) k] = 0.5 - 0.5 * std::cos (2 * M_PI * k / size);
    std::vector<cpx> buf ((size_t) size);
    for (long start = -size / 2; start < (long) x.size() - size / 2; start += hop)
    {
        for (int k = 0; k < size; ++k)
        {
            const long idx = start + k;
            buf[(size_t) k] = (idx >= 0 && idx < (long) x.size()) ? x[(size_t) idx] * win[(size_t) k] : 0.0;
        }
        fft (buf);
        std::vector<float> mag ((size_t) size / 2 + 1);
        for (int k = 0; k <= size / 2; ++k) mag[(size_t) k] = (float) std::abs (buf[(size_t) k]);
        out.push_back (std::move (mag));
    }
    return out;
}

double median (std::vector<double> v)
{
    if (v.empty()) return 0.0;
    std::nth_element (v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

double percentile (std::vector<double> v, double p)
{
    if (v.empty()) return 0.0;
    std::sort (v.begin(), v.end());
    return v[(size_t) std::clamp ((int) std::lround (p * (v.size() - 1)), 0, (int) v.size() - 1)];
}

std::string lower (std::string s) { for (auto& c : s) c = (char) std::tolower ((unsigned char) c); return s; }

std::vector<std::string> tokens (const std::string& name)
{
    std::string base = name;
    const auto slash = base.find_last_of ("/\\");
    if (slash != std::string::npos) base = base.substr (slash + 1);
    const auto dot = base.find_last_of ('.');
    if (dot != std::string::npos) base = base.substr (0, dot);
    std::vector<std::string> t;
    std::string cur;
    for (char c : base)
    {
        if (c == '_' || c == '-' || c == ' ' || c == '(' || c == ')' || c == '[' || c == ']' || c == ',')
        { if (! cur.empty()) t.push_back (cur); cur.clear(); }
        else cur += c;
    }
    if (! cur.empty()) t.push_back (cur);
    return t;
}

// ---- features ----
struct Features
{
    double sr = 44100, hopSec = 0.0;
    std::vector<double> levelDb;      // per hop
    std::vector<double> flux;         // onset strength per hop
    struct Onset { double time; double strength; double rise; double peakRel; double contrast = 0.0; double shape = 0.0; };
    std::vector<std::vector<float>> bands;   // per hop: log energy in 40 bands (60 Hz - 8 kHz)
    std::vector<Onset> onsets;
    double loud = -20.0;              // the loop's loud level (90th percentile)
    // dominant pitch (for screech mode)
    double pitchHopSec = 0.0;
    std::vector<double> domPitch;     // MIDI float, -1 if quiet
};

Features analyseAudio (const std::vector<float>& x, double sr)
{
    Features f;
    f.sr = sr;
    const int hop = std::max (64, (int) std::lround (sr * 0.0029));   // ~2.9 ms
    f.hopSec = hop / sr;
    const int win = hop * 2;
    for (size_t start = 0; start + 1 < x.size(); start += (size_t) hop)
    {
        double acc = 0;
        int n = 0;
        for (int k = -win / 2; k < win / 2; ++k)
        {
            const long idx = (long) start + k;
            if (idx < 0 || idx >= (long) x.size()) continue;
            acc += (double) x[(size_t) idx] * x[(size_t) idx];
            ++n;
        }
        f.levelDb.push_back (10 * std::log10 (acc / std::max (1, n) + 1e-12));
    }
    f.loud = percentile (f.levelDb, 0.9);

    // spectral flux on a 1024-point (at 44.1 kHz) frame, same hop as the level
    int size = 1024;
    while (size < sr * 0.023) size *= 2;
    const auto spec = spectrogram (x, size, hop);
    const int maxBin = std::min ((int) spec.front().size() - 1, (int) (8000.0 / sr * size));
    std::vector<double> prev ((size_t) maxBin + 1, 0.0);
    const int numBands = 40;
    std::vector<int> bandEdge;
    for (int b = 0; b <= numBands; ++b)
        bandEdge.push_back (std::max (1, (int) std::lround (60.0 * std::pow (8000.0 / 60.0, (double) b / numBands) / sr * size)));
    for (auto& frame : spec)
    {
        std::vector<float> be ((size_t) numBands);
        for (int b = 0; b < numBands; ++b)
        {
            double e = 0;
            for (int k = bandEdge[(size_t) b]; k < std::max (bandEdge[(size_t) b] + 1, bandEdge[(size_t) b + 1]) && k < (int) frame.size(); ++k) e += (double) frame[(size_t) k] * frame[(size_t) k];
            be[(size_t) b] = (float) (10 * std::log10 (e + 1e-9));
        }
        f.bands.push_back (std::move (be));
        double sum = 0;
        for (int k = 2; k <= maxBin; ++k)
        {
            const double v = std::log1p (100.0 * frame[(size_t) k]);
            sum += std::max (0.0, v - prev[(size_t) k]);
            prev[(size_t) k] = v;
        }
        f.flux.push_back (sum);
    }
    f.flux.resize (f.levelDb.size(), 0.0);

    // onset picking: local maximum above an adaptive threshold, at least 35 ms apart.
    // Strength is scaled to the typical strong hit (not the single biggest spike, which is often
    // the jump from silence at the very start of the file).
    const double fmax = std::max (1e-9, *std::max_element (f.flux.begin(), f.flux.end()));
    const int w = (int) std::lround (0.1 / f.hopSec);
    const int minGap = (int) std::lround (0.035 / f.hopSec);
    int last = -minGap;
    for (int i = 2; i + 2 < (int) f.flux.size(); ++i)
    {
        const double v = f.flux[(size_t) i];
        if (v < f.flux[(size_t) i - 1] || v < f.flux[(size_t) i + 1]) continue;
        std::vector<double> local;
        for (int k = std::max (0, i - w); k < std::min ((int) f.flux.size(), i + w); ++k) local.push_back (f.flux[(size_t) k]);
        const double thr = median (local) + 0.08 * fmax;
        if (v < thr || i - last < minGap) continue;
        f.onsets.push_back ({ std::max (0.0, (i - 1) * f.hopSec), std::min (1.0, v / fmax), 0.0, 0.0, v / std::max (1e-9, median (local)) });
        last = i;
    }
    // how sharply the level jumps (from the dip just before to the peak just after), and how loud it gets
    {
        std::vector<Features::Onset> kept;
        for (auto o : f.onsets)
        {
            // refine the time: the analysis window sees a note coming a little early, so move to
            // where the level climbs fastest just after the spectral peak
            {
                const int L = (int) f.levelDb.size();
                const int a = std::max (2, (int) std::lround ((o.time - 0.01) / f.hopSec));
                const int b = std::min (L - 3, (int) std::lround ((o.time + 0.05) / f.hopSec));
                double bestSlope = -1e9; int bestK = -1;
                for (int k = a; k <= b; ++k)
                {
                    const double slope = f.levelDb[(size_t) k + 2] - f.levelDb[(size_t) k - 2];
                    if (slope > bestSlope) { bestSlope = slope; bestK = k; }
                }
                if (bestK >= 0 && bestSlope > 3.0) o.time = std::max (0.0, (bestK - 1) * f.hopSec);
            }
            double before = 1e9, after = -200, peak = -200;
            for (double t = o.time - 0.025; t <= o.time; t += f.hopSec)
            {
                const int k = std::clamp ((int) std::lround (t / f.hopSec), 0, (int) f.levelDb.size() - 1);
                before = std::min (before, f.levelDb[(size_t) k]);
            }
            for (double t = o.time; t < o.time + 0.04; t += f.hopSec)
            {
                const int k = std::clamp ((int) std::lround (t / f.hopSec), 0, (int) f.levelDb.size() - 1);
                if (t < o.time + 0.015) after = std::max (after, f.levelDb[(size_t) k]);
                peak = std::max (peak, f.levelDb[(size_t) k]);
            }
            o.rise = after - before;
            o.peakRel = peak - f.loud;
            // spectrum shape change: compare the (level-normalised) band profile before and after
            {
                auto avgProfile = [&] (double a, double b)
                {
                    std::vector<double> p (f.bands.front().size(), 0.0);
                    int n = 0;
                    for (double t = a; t < b; t += f.hopSec)
                    {
                        const int k = (int) std::lround (t / f.hopSec);
                        if (k < 0 || k >= (int) f.bands.size()) continue;
                        for (size_t j = 0; j < p.size(); ++j) p[j] += f.bands[(size_t) k][j];
                        ++n;
                    }
                    if (n == 0) return p;
                    double mean = 0;
                    for (auto& v : p) { v /= n; mean += v; }
                    mean /= p.size();
                    for (auto& v : p) v -= mean;   // ignore overall loudness (pumping, swells)
                    return p;
                };
                const auto pb = avgProfile (o.time - 0.035, o.time - 0.005), pa = avgProfile (o.time + 0.01, o.time + 0.045);
                double num = 0, da = 0, db = 0;
                for (size_t j = 0; j < pb.size(); ++j) { num += pa[j] * pb[j]; da += pa[j] * pa[j]; db += pb[j] * pb[j]; }
                o.shape = 1.0 - num / std::max (1e-9, std::sqrt (da * db));   // 0 = same shape, up to 2
            }
            // wobble inside a held note: no real jump
            // a real hit: a big level jump, or a jump that comes with a new sound shape or a strong
            // spectral onset; or a clear change of sound shape on its own (slow attacks, legato notes).
            // Wobble (tremolo, filter wobble, sidechain) changes the level but not the shape.
            const bool realHit = (o.rise >= 3.0 && (o.rise >= 9.0 || o.shape >= 0.08 || o.strength >= 0.35))
                              || o.shape >= 0.15 || (o.strength >= 0.5 && o.rise >= 1.0);
            if (! keepAllOnsetsForDebug && ! realHit) continue;
            // two peaks refined to the same moment
            if (! kept.empty() && std::abs (o.time - kept.back().time) < 0.008) { kept.back().strength = std::max (kept.back().strength, o.strength); continue; }
            // an echo right after a stronger hit (a second transient in the same attack)
            if (! kept.empty() && o.time - kept.back().time < 0.045 && o.strength <= kept.back().strength && o.rise < 10.0) continue;
            kept.push_back (o);
        }
        f.onsets = kept;
    }

    // dominant pitch track: strongest peak 150 Hz - 5 kHz, interpolated
    int psize = 4096;
    while (psize < sr * 0.09) psize *= 2;
    const int phop = std::max (128, (int) std::lround (sr * 0.0058));
    f.pitchHopSec = phop / sr;
    const auto ps = spectrogram (x, psize, phop);
    const int lo = (int) std::ceil (150.0 / sr * psize), hiB = (int) std::floor (5000.0 / sr * psize);
    for (auto& frame : ps)
    {
        int best = lo;
        for (int k = lo; k <= hiB; ++k) if (frame[(size_t) k] > frame[(size_t) best]) best = k;
        double binF = best;
        if (best > lo && best < hiB)
        {
            const double a = std::log (frame[(size_t) best - 1] + 1e-12), b = std::log (frame[(size_t) best] + 1e-12),
                         c = std::log (frame[(size_t) best + 1] + 1e-12);
            const double den = a - 2 * b + c;
            if (std::abs (den) > 1e-12) binF += 0.5 * (a - c) / den;
        }
        const double hz = binF * sr / psize;
        f.domPitch.push_back (frame[(size_t) best] > 1e-4 ? 69.0 + 12.0 * std::log2 (hz / 440.0) : -1.0);
    }
    return f;
}

double levelAt (const Features& f, double t)
{
    const int i = std::clamp ((int) std::lround (t / f.hopSec), 0, (int) f.levelDb.size() - 1);
    return f.levelDb[(size_t) i];
}

// tempo from onset autocorrelation (70-200 BPM). confidence = peak / average (about 1.0 = no clear beat)
double estimateTempo (const Features& f, double* confidence = nullptr)
{
    const auto& o = f.flux;
    double best = 0, bestBpm = 120, sum = 0;
    int n = 0;
    for (double bpm = 70; bpm <= 200; bpm += 0.5)
    {
        const double lag = 60.0 / bpm / f.hopSec;
        double acc = 0;
        for (int mult : { 1, 2, 4 })
        {
            const int L = (int) std::lround (lag * mult);
            for (size_t i = (size_t) L; i < o.size(); ++i) acc += o[i] * o[i - (size_t) L] / mult;
        }
        sum += acc; ++n;
        if (acc > best) { best = acc; bestBpm = bpm; }
    }
    if (confidence) *confidence = sum > 0 ? best / (sum / n) : 1.0;
    return bestBpm;
}

// how strongly the rhythm supports one exact tempo (relative to the average over 70-200 BPM)
double tempoSupport (const Features& f, double bpm)
{
    const auto& o = f.flux;
    auto at = [&] (double b)
    {
        const double lag = 60.0 / b / f.hopSec;
        double acc = 0;
        for (int mult : { 1, 2, 4 })
        {
            const int L = (int) std::lround (lag * mult);
            for (size_t i = (size_t) L; i < o.size(); ++i) acc += o[i] * o[i - (size_t) L] / mult;
        }
        return acc;
    };
    double sum = 0; int n = 0;
    for (double b = 70; b <= 200; b += 2) { sum += at (b); ++n; }
    const double mean = sum / std::max (1, n);
    double v = at (bpm);
    if (bpm / 2 >= 60) v = std::max (v, 0.9 * at (bpm / 2));
    if (bpm * 2 <= 240) v = std::max (v, 0.9 * at (bpm * 2));
    return mean > 0 ? v / mean : 1.0;
}

struct WorkNote
{
    double start, end;   // seconds
    int pitch;
    double amp;
    float conf;
    bool snapped = false;
};

// ---------------- clean / chords clean-up ----------------
bool isHarmonicInterval (int d) { return d == 12 || d == 19 || d == 24 || d == 28 || d == 31; }

double overlapSec (const WorkNote& a, const WorkNote& b) { return std::max (0.0, std::min (a.end, b.end) - std::max (a.start, b.start)); }

void removeGhosts (std::vector<WorkNote>& notes, double ampRatio, bool fifths = false)
{
    std::vector<bool> drop (notes.size(), false);
    for (size_t i = 0; i < notes.size(); ++i)
        for (size_t j = 0; j < notes.size(); ++j)
        {
            if (i == j || drop[j]) continue;
            const auto& n = notes[i]; const auto& m = notes[j];   // is n a ghost of m?
            const int d = n.pitch - m.pitch;
            const bool harmonic = isHarmonicInterval (d) || d == -12;
            const bool fifthLayer = fifths && (d == 7 || d == -5);   // a fifth layer sounding with the note (or an octave below it)
            if (! harmonic && ! fifthLayer) continue;
            if (overlapSec (n, m) < 0.6 * (n.end - n.start)) continue;
            if (n.amp < m.amp * (fifthLayer ? 1.5 : ampRatio)) { drop[i] = true; break; }
        }
    std::vector<WorkNote> kept;
    for (size_t i = 0; i < notes.size(); ++i) if (! drop[i]) kept.push_back (notes[i]);
    notes = kept;
}

bool hasOnsetNear (const Features& f, double t, double tol, double minStrength)
{
    for (auto& o : f.onsets) if (std::abs (o.time - t) <= tol && o.strength >= minStrength) return true;
    return false;
}

void mergeFragments (std::vector<WorkNote>& notes, const Features& f, double maxGap)
{
    std::sort (notes.begin(), notes.end(), [] (auto& a, auto& b) { return a.pitch != b.pitch ? a.pitch < b.pitch : a.start < b.start; });
    std::vector<WorkNote> out;
    for (auto& n : notes)
    {
        if (out.empty()) { out.push_back (n); continue; }
        bool hitBefore = false;   // a real hit just before (or at) this fragment: it's a new note
        for (auto& o : f.onsets)
            if (o.time > n.start - 0.07 && o.time < n.start + 0.03 && o.time > out.back().start + 0.05 && (o.rise >= 3.0 || o.strength >= 0.3)) hitBefore = true;
        if (! out.empty() && out.back().pitch == n.pitch && n.start - out.back().end <= maxGap && ! hitBefore)
        {
            out.back().end = std::max (out.back().end, n.end);
            out.back().amp = std::max (out.back().amp, n.amp);
            continue;
        }
        out.push_back (n);
    }
    std::sort (out.begin(), out.end(), [] (auto& a, auto& b) { return a.start != b.start ? a.start < b.start : a.pitch < b.pitch; });
    notes = out;
}

void splitReattacks (std::vector<WorkNote>& notes, const Features& f)
{
    std::vector<WorkNote> out;
    for (auto n : notes)
    {
        for (auto& o : f.onsets)
        {
            // re-striking the same note shows up as a level jump (a filter sweep alone doesn't count)
            if (! (o.rise >= 9.0 || (o.rise >= 3.0 && (o.shape >= 0.1 || o.strength >= 0.45))) || o.time <= n.start + 0.06 || o.time >= n.end - 0.04) continue;
            auto first = n;
            first.end = o.time;
            out.push_back (first);
            n.start = o.time;
            n.snapped = true;
        }
        out.push_back (n);
    }
    notes = out;
}

void snapStartsToOnsets (std::vector<WorkNote>& notes, const Features& f, double tol)
{
    for (auto& n : notes)
    {
        double best = tol + 1;
        double bt = n.start;
        for (auto& o : f.onsets)
            if (std::abs (o.time - n.start) < best && o.strength >= 0.12) { best = std::abs (o.time - n.start); bt = o.time; }
        if (best <= tol) { n.start = bt; n.snapped = true; }
    }
}

// Audio hits with no note: take the model's strongest pitch right after the hit
void addMissedNotes (std::vector<WorkNote>& notes, const Features& f, const Posteriorgram& pg, double sixteenth)
{
    for (size_t k = 0; k < f.onsets.size(); ++k)
    {
        const auto& o = f.onsets[k];
        if (o.strength < 0.3) continue;
        bool covered = false;
        for (auto& n : notes)
            if (std::abs (n.start - o.time) < 0.05 || (n.start < o.time - 0.05 && n.end > o.time + 0.03)) { covered = true; break; }
        if (covered) continue;
        const double next = k + 1 < f.onsets.size() ? f.onsets[k + 1].time : o.time + 2 * sixteenth;
        const double end = std::min (next, o.time + 2 * sixteenth);
        int a = 0, b = 0;
        while (a < pg.frames && BasicPitch::frameToSeconds (a) < o.time) ++a;
        b = a;
        while (b < pg.frames && BasicPitch::frameToSeconds (b) < end) ++b;
        if (b <= a) continue;
        int bestP = -1; double bestV = 0;
        for (int p = 0; p < 88; ++p)
        {
            double v = 0;
            for (int t = a; t < b; ++t) v += pg.noteAt (t, p);
            v /= (b - a);
            if (v > bestV) { bestV = v; bestP = p; }
        }
        if (bestP < 0 || bestV < 0.18) continue;
        notes.push_back ({ o.time, end, bestP + 21, bestV, 0.45f, true });
    }
    std::sort (notes.begin(), notes.end(), [] (auto& a, auto& b) { return a.start != b.start ? a.start < b.start : a.pitch < b.pitch; });
}

bool isMonophonic (const std::vector<WorkNote>& notes)
{
    int overlapping = 0;
    for (size_t i = 0; i < notes.size(); ++i)
        for (size_t j = i + 1; j < notes.size(); ++j)
            if (overlapSec (notes[i], notes[j]) > 0.3 * std::min (notes[i].end - notes[i].start, notes[j].end - notes[j].start)) { ++overlapping; break; }
    return overlapping < 0.4 * notes.size();
}

void forceMono (std::vector<WorkNote>& notes, const Features& f)
{
    std::sort (notes.begin(), notes.end(), [] (auto& a, auto& b) { return a.start < b.start; });
    std::vector<WorkNote> out;
    for (auto& n : notes)
    {
        if (! out.empty())
        {
            auto& p = out.back();
            const double ov = overlapSec (p, n);
            if (ov > 0.5 * std::min (p.end - p.start, n.end - n.start) && std::abs (n.start - p.start) < 0.04)
            {
                if (n.amp > p.amp) p = n;   // same moment: keep the stronger note
                continue;
            }
            // a weaker note beginning inside another one, with no hit of its own, is part of that sound
            bool ownHit = false;
            for (auto& o : f.onsets) if (std::abs (o.time - n.start) < 0.04 && (o.rise >= 3.0 || o.strength >= 0.3)) { ownHit = true; break; }
            if (p.end > n.start + 0.03 && ! ownHit && n.amp <= p.amp * 1.2) continue;
            if (p.end > n.start) p.end = n.start;
        }
        out.push_back (n);
    }
    notes = out;
}

// ---------------- screech / hoover mode ----------------
struct Segment { double start, end; double pitch; double level; };

std::vector<Segment> screechSegments (const Features& f, double sensitivity)
{
    std::vector<Segment> segs;
    // a screech note is a sharp, loud hit; softer swells and echoes in between are part of the sound
    const double bigRise = 7.5 - 3.0 * sensitivity, smallRise = 4.5 - 2.0 * sensitivity;
    const double gate = -(4.0 + 4.0 * sensitivity), fullLoud = -(1.0 + 2.0 * sensitivity);
    std::vector<double> starts;
    for (auto& o : f.onsets)
    {
        if (o.peakRel < gate) continue;
        if (! (o.rise >= bigRise || (o.rise >= smallRise && o.peakRel >= fullLoud))) continue;
        if (! starts.empty() && o.time - starts.back() < 0.06) continue;
        starts.push_back (o.time);
    }
    const double total = f.levelDb.size() * f.hopSec;
    for (size_t k = 0; k < starts.size(); ++k)
    {
        const double s = starts[k];
        const double limit = k + 1 < starts.size() ? starts[k + 1] : total;
        // the hit ends at the sharp drop after it (the quieter layer that swells back in afterwards
        // is part of the sound, not a note)
        double peakLevel = -200;
        for (double t = s; t < std::min (limit, s + 0.06); t += f.hopSec) peakLevel = std::max (peakLevel, levelAt (f, t));
        const double endLevel = std::max (peakLevel - 12.0, f.loud - 16.0);
        double end = limit;
        int below = 0;
        for (double t = s + 0.02; t < limit; t += f.hopSec)
        {
            below = levelAt (f, t) < endLevel ? below + 1 : 0;
            if (below * f.hopSec >= 0.005) { end = t - (below - 1) * f.hopSec; break; }
        }
        segs.push_back ({ s, end, 0.0, peakLevel });
    }
    return segs;
}

// Screech pitch: every hit of the same patch moves through the same tone sweep. Learn that sweep
// (the median across hits, lined up at each hit's start), then measure how far each hit is shifted
// from it. The shift is the melody. Returns per segment: shift in semitones (float) and agreement 0..1.
std::vector<std::pair<double, double>> screechShifts (const Features& f, const std::vector<Segment>& segs, double& sweepCentre)
{
    const int maxFrames = (int) std::lround (0.6 / f.pitchHopSec);
    std::vector<std::vector<double>> traj;
    for (auto& sg : segs)
    {
        std::vector<double> t;
        const int n = std::min (maxFrames, (int) ((sg.end - sg.start) / f.pitchHopSec));
        for (int j = 0; j < n; ++j)
        {
            const int i = (int) std::lround (sg.start / f.pitchHopSec) + j;
            t.push_back (i >= 0 && i < (int) f.domPitch.size() ? f.domPitch[(size_t) i] : -1.0);
        }
        traj.push_back (t);
    }
    std::vector<double> sweep ((size_t) maxFrames, -1.0);
    std::vector<double> all;
    for (int j = 0; j < maxFrames; ++j)
    {
        std::vector<double> v;
        for (auto& t : traj) if (j < (int) t.size() && t[(size_t) j] > 0) v.push_back (t[(size_t) j]);
        if (v.size() >= 2) { sweep[(size_t) j] = median (v); all.push_back (sweep[(size_t) j]); }
    }
    sweepCentre = all.empty() ? 60.0 : median (all);

    std::vector<std::pair<double, double>> out;
    for (auto& t : traj)
    {
        std::vector<double> d;
        for (size_t j = 0; j < t.size(); ++j)
            if (t[j] > 0 && sweep[j] > 0) d.push_back (t[j] - sweep[j]);
        if (d.empty()) { out.push_back ({ 0.0, 0.0 }); continue; }
        // most common shift (robust to the odd frame where the sweep lines up differently)
        double best = 0; int bestCount = -1;
        for (int c = -12; c <= 12; ++c)
        {
            const int count = (int) std::count_if (d.begin(), d.end(), [c] (double x) { return std::abs (x - c) < 0.5; });
            if (count > bestCount) { bestCount = count; best = c; }
        }
        std::vector<double> near;
        for (double x : d) if (std::abs (x - best) < 0.5) near.push_back (x);
        const double shift = near.empty() ? best : median (near);
        out.push_back ({ shift, (double) bestCount / d.size() });
    }
    return out;
}

const char* kindNames[] = { "Auto", "Clean", "Screech / hoover", "Chords" };
} // namespace

const char* soundKindName (SoundKind k) { return kindNames[(int) k]; }

int rootFromFileName (const std::string& name)
{
    static const std::regex re (R"(^([A-Ga-g])(#|b|s|sharp|flat)?(m|min|minor|maj|major)?$)");
    int found = -1;
    for (auto& t : tokens (name))
    {
        std::smatch m;
        if (t.size() > 7 || ! std::regex_match (t, m, re)) continue;
        // a lone lower-case letter is too ambiguous to be a key
        if (t.size() == 1 && std::islower ((unsigned char) t[0])) continue;
        static const int base[] = { 9, 11, 0, 2, 4, 5, 7 };   // A B C D E F G
        int pc = base[std::toupper ((unsigned char) m[1].str()[0]) - 'A'];
        const auto acc = lower (m[2].str());
        if (acc == "#" || acc == "s" || acc == "sharp") pc += 1;
        if (acc == "b" || acc == "flat") pc -= 1;
        found = (pc + 12) % 12;
    }
    return found;
}

double bpmFromFileName (const std::string& name)
{
    static const std::regex withBpm (R"((\d{2,3}(?:\.\d+)?)\s*bpm)", std::regex::icase);
    std::smatch m;
    std::string base = name;
    const auto slash = base.find_last_of ("/\\");
    if (slash != std::string::npos) base = base.substr (slash + 1);
    if (std::regex_search (base, m, withBpm))
    {
        const double v = std::stod (m[1].str());
        if (v >= 50 && v <= 250) return v;
    }
    for (auto& t : tokens (name))
    {
        if (t.empty() || t[0] == '0' || t.size() > 3 || ! std::all_of (t.begin(), t.end(), [] (char c) { return std::isdigit ((unsigned char) c); })) continue;
        const double v = std::stod (t);
        if (v >= 60 && v <= 220) return v;
    }
    return 0.0;
}

ConvertResult AudioToMidi::convert (const std::vector<float>& monoIn, double sr, const ConvertSettings& s) const
{
    ConvertResult r;
    if (! model.isLoaded()) { r.message = "The note model didn't load."; return r; }
    if (monoIn.size() < (size_t) (sr * 0.25)) { r.message = "That audio is too short to convert."; return r; }

    // normalise for analysis
    std::vector<float> x = monoIn;
    float peak = 0;
    for (float v : x) peak = std::max (peak, std::abs (v));
    if (peak < 1e-5f) { r.message = "That audio is silent."; return r; }
    for (auto& v : x) v *= 0.9f / peak;
    const double duration = x.size() / sr;

    auto feat = analyseAudio (x, sr);

    // ---- tempo and length ----
    const int bpb = std::max (1, s.beatsPerBar);
    const double fileBpm = bpmFromFileName (s.fileName);
    if (s.bpm > 0) { r.bpm = s.bpm; r.bpmSource = "you"; }
    else if (fileBpm > 0) { r.bpm = fileBpm; r.bpmSource = "file name"; }
    else
    {
        std::vector<double> cands;
        for (int bars : { 1, 2, 3, 4, 6, 8, 12, 16, 32 })
        {
            const double b = bars * bpb * 60.0 / duration;
            if (b >= 70 && b <= 200) cands.push_back (b);
        }
        double chosen = 0;
        if (s.hostBpm > 0)
            for (double c : cands) if (std::abs (c - s.hostBpm) / s.hostBpm < 0.02) { chosen = c; r.bpmSource = "project"; }
        if (chosen == 0 && ! cands.empty())
        {
            double conf = 1.0;
            const double est = estimateTempo (feat, &conf);
            const bool clearBeat = conf >= 1.1;
            (void) est;
            double bestScore = -1e9;
            for (double c : cands)
            {
                const int bars = (int) std::lround (c * duration / 60.0 / bpb);
                const bool powerOfTwo = (bars & (bars - 1)) == 0;
                double score;
                if (clearBeat)
                    score = tempoSupport (feat, c) * (powerOfTwo ? 1.08 : 1.0);   // the rhythm decides
                else
                    score = -(std::abs (std::log2 (c / 128.0)) + (powerOfTwo ? 0.0 : 1.0));   // 1/2/4/8 bars at dance tempos
                if (score > bestScore) { bestScore = score; chosen = c; }
            }
            r.bpmSource = "loop length";
        }
        if (chosen == 0) { chosen = s.hostBpm > 0 ? s.hostBpm : estimateTempo (feat); r.bpmSource = s.hostBpm > 0 ? "project" : "loop length"; }
        r.bpm = chosen;
    }
    r.bars = std::max (1, (int) std::lround (duration * r.bpm / 60.0 / bpb));
    r.lengthBeats = r.bars * bpb;
    const double spb = 60.0 / r.bpm;
    const double sixteenth = spb / 4.0;

    // ---- de-pump: sidechain pumping ducks every beat the same way. Measure that shape
    // (the average level at each point of the beat) and undo it, so hits under the duck
    // are as visible as the rest.
    {
        const int phases = 32;
        std::vector<std::vector<double>> byPhase ((size_t) phases);
        for (size_t i = 0; i < feat.levelDb.size(); ++i)
        {
            const double t = i * feat.hopSec;
            const double ph = std::fmod (t / spb, 1.0);
            if (feat.levelDb[i] > feat.loud - 40) byPhase[(size_t) std::min (phases - 1, (int) (ph * phases))].push_back (feat.levelDb[i]);
        }
        std::vector<double> prof ((size_t) phases, 0.0);
        bool ok = true;
        for (int k = 0; k < phases; ++k) { if (byPhase[(size_t) k].size() < 3) { ok = false; break; } prof[(size_t) k] = median (byPhase[(size_t) k]); }
        if (ok)
        {
            const double top = *std::max_element (prof.begin(), prof.end()), bottom = *std::min_element (prof.begin(), prof.end());
            // pumping: a deep dip at the start of the beat that recovers through it
            const double early = (prof[0] + prof[1] + prof[2]) / 3.0, late = (prof[(size_t) phases - 3] + prof[(size_t) phases - 2] + prof[(size_t) phases - 1]) / 3.0;
            if (top - bottom > 5.0 && late - early > 4.0)
            {
                for (size_t i = 0; i < x.size(); ++i)
                {
                    const double ph = std::fmod (i / sr / spb, 1.0) * phases;
                    const int k0 = (int) ph % phases, k1 = (k0 + 1) % phases;
                    const double v = prof[(size_t) k0] + (prof[(size_t) k1] - prof[(size_t) k0]) * (ph - (int) ph);
                    x[i] *= (float) std::pow (10.0, std::min (12.0, top - v) / 20.0);
                }
                float pk2 = 0;
                for (float v : x) pk2 = std::max (pk2, std::abs (v));
                for (auto& v : x) v *= 0.9f / std::max (1e-6f, pk2);
                feat = analyseAudio (x, sr);
                r.kindReason += "";   // (pumping removed)
            }
        }
    }

    // ---- the note model ----
    const auto y22 = resample (x, sr, BasicPitch::sampleRate);
    const auto pg = model.run (y22);
    ExtractSettings es;
    es.onsetThreshold = (float) (0.5 + 0.4 * (0.5 - s.sensitivity));
    es.frameThreshold = (float) (0.3 + 0.2 * (0.5 - s.sensitivity));
    es.minNoteFrames = std::clamp ((int) std::lround (0.55 * sixteenth * BasicPitch::sampleRate / BasicPitch::hop), 2, 11);
    const auto bpNotes = BasicPitch::extractNotes (pg, es);

    std::vector<WorkNote> notes;
    for (auto& n : bpNotes) notes.push_back ({ n.start, n.end, n.pitch, n.amplitude, (float) std::clamp (n.amplitude / 0.45, 0.0, 1.0), false });

    // ---- what kind of sound is it? ----
    r.kind = s.kind;
    if (r.kind == SoundKind::automatic)
    {
        const auto nm = lower (s.fileName);
        int strongOnsets = 0, matched = 0;
        for (auto& o : feat.onsets)
        {
            if (o.strength < 0.3) continue;
            ++strongOnsets;
            for (auto& n : notes) if (std::abs (n.start - o.time) < 0.06) { ++matched; break; }
        }
        const double coverage = strongOnsets ? (double) matched / strongOnsets : 1.0;

        // chords: several different notes starting together
        std::vector<std::vector<const WorkNote*>> groups;
        for (auto& n : notes)
        {
            if (! groups.empty() && std::abs (groups.back().front()->start - n.start) < 0.04) groups.back().push_back (&n);
            else groups.push_back ({ &n });
        }
        int poly = 0;
        for (auto& g : groups)
        {
            double mx = 0;
            for (auto* n : g) mx = std::max (mx, n->amp);
            std::set<int> pcs;
            for (auto* n : g) if (n->amp >= 0.5 * mx) pcs.insert (n->pitch % 12);
            // a real chord has more than octaves and fifths (a detuned / power-fifth layer isn't a chord)
            bool hasThird = false;
            for (int a : pcs) for (int b : pcs)
            {
                const int iv = ((b - a) % 12 + 12) % 12;
                if (iv != 0 && iv != 7 && iv != 5) hasThird = true;
            }
            poly += (pcs.size() >= 3 || (pcs.size() == 2 && hasThird)) ? 1 : 0;
        }
        const bool screechName = nm.find ("screech") != std::string::npos || nm.find ("hoover") != std::string::npos
                              || nm.find ("growl") != std::string::npos || nm.find ("reese") != std::string::npos
                              || nm.find ("scream") != std::string::npos;
        const bool chordName = nm.find ("chord") != std::string::npos || nm.find ("pad") != std::string::npos;

        if (screechName && coverage < 0.8)       { r.kind = SoundKind::screech; r.kindReason = "the file name says screech/hoover and the notes are hard to hear directly"; }
        else if (chordName || (groups.size() >= 3 && poly >= 0.4 * groups.size()))
                                                 { r.kind = SoundKind::chords; r.kindReason = chordName ? "the file name says chords/pad" : "several notes start together"; }
        else if (strongOnsets >= 4 && coverage < 0.5)
                                                 { r.kind = SoundKind::screech; r.kindReason = "the pitch is hard to read directly (distorted or noisy sound)"; }
        else                                     { r.kind = SoundKind::clean; r.kindReason = "clear notes"; }
    }
    else r.kindReason = "set by you";

    int rootPc = s.rootPitchClass >= 0 ? s.rootPitchClass : rootFromFileName (s.fileName);
    r.rootSource = s.rootPitchClass >= 0 ? "you" : (rootPc >= 0 ? "file name" : "");

    // ---- notes for each kind ----
    if (r.kind == SoundKind::screech)
    {
        const auto segs = screechSegments (feat, s.sensitivity);
        notes.clear();
        if (! segs.empty())
        {
            // movement: each hit's shift from the patch's own tone sweep
            double sweepCentre = 60.0;
            const auto shifts = screechShifts (feat, segs, sweepCentre);
            const double ref = sweepCentre;
            std::vector<int> rel;
            std::vector<float> conf;
            for (auto& sh : shifts)
            {
                rel.push_back ((int) std::lround (sh.first));
                const double frac = std::abs (sh.first - std::lround (sh.first));
                conf.push_back ((float) std::clamp ((1.0 - 2.0 * frac) * (0.4 + 0.6 * sh.second), 0.0, 1.0));
            }

            // anchor: which pitch class is the main pitch? With a root, pick the mapping that makes
            // the root the note the riff lands on and fits a common key best.
            int mainPc = ((int) std::lround (ref) % 12 + 12) % 12;
            if (rootPc >= 0)
            {
                double bestScore = -1e9;
                for (int t = 0; t < 12; ++t)
                {
                    std::vector<Note> trial;
                    for (size_t k = 0; k < segs.size(); ++k)
                        trial.push_back ({ segs[k].start / spb, (segs[k].end - segs[k].start) / spb, 60 + t + rel[k], 100 });
                    const auto w = homeWeights (trial, bpb);
                    double total = 0, rootW = 0;
                    for (auto& kv : w) { total += kv.second; if (kv.first == rootPc) rootW = kv.second; }
                    int bestOff = (int) trial.size();
                    for (int sc = 0; sc < 10; ++sc) bestOff = std::min (bestOff, countOffKey (trial, { rootPc, sc }));
                    const double score = 2.0 * rootW / std::max (1e-9, total) - (double) bestOff / trial.size();
                    if (score > bestScore) { bestScore = score; mainPc = (60 + t) % 12; }
                }
            }
            else
            {
                rootPc = mainPc;
                r.rootSource = "the sound (check it)";
            }
            // octave: leads around the middle of the keyboard, low sounds down low
            const double refHz = 440.0 * std::pow (2.0, (ref - 69) / 12.0);
            const int lo = refHz < 250 ? 36 : 60;
            int mainPitch = lo;
            while (mainPitch % 12 != mainPc) ++mainPitch;

            for (size_t k = 0; k < segs.size(); ++k)
            {
                const double vel = std::clamp (80.0 + 3.0 * (segs[k].level - feat.loud), 40.0, 127.0);
                notes.push_back ({ segs[k].start, segs[k].end, std::clamp (mainPitch + rel[k], 0, 127), vel / 127.0, conf[k], true });
            }
        }
    }
    else if (r.kind == SoundKind::chords)
    {
        removeGhosts (notes, 0.3);
        mergeFragments (notes, feat, std::max (0.12, 2.0 * sixteenth));
        snapStartsToOnsets (notes, feat, 0.08);
        for (auto& n : notes)
        {
            if (n.snapped) continue;
            double best = 1e9, bt = n.start;
            for (auto& o : feat.onsets)
            {
                const double d = n.start - o.time;   // positive: the hit is earlier
                if (d > 0 && d <= 1.2 * sixteenth && (o.rise >= 3.0 || o.shape >= 0.15 || o.strength >= 0.3) && d < best) { best = d; bt = o.time; }
            }
            if (best < 1e9) { n.start = bt; n.snapped = true; }
        }
        // notes that start a little after a chord, with no hit of their own, belong to that chord
        std::sort (notes.begin(), notes.end(), [] (auto& a, auto& b) { return a.start < b.start; });
        for (size_t i = 1; i < notes.size(); ++i)
            for (size_t j = 0; j < i; ++j)
            {
                const double gap = notes[i].start - notes[j].start;
                if (gap > 0.0 && gap <= 1.1 * sixteenth && ! hasOnsetNear (feat, notes[i].start, 0.03, 0.2))
                { notes[i].start = notes[j].start; break; }
            }
        // a note held across a chord change is played again with the new chord
        {
            std::set<double> chordStarts;
            for (auto& n : notes) chordStarts.insert (n.start);
            std::vector<WorkNote> split;
            for (auto n : notes)
            {
                for (double cs : chordStarts)
                {
                    if (cs <= n.start + 0.5 * sixteenth || cs >= n.end - 0.5 * sixteenth) continue;
                    // only where at least two other notes start (a real chord change)
                    int starting = 0;
                    for (auto& m : notes) starting += std::abs (m.start - cs) < 1e-6 ? 1 : 0;
                    if (starting < 2) continue;
                    // still played after the change (a reverb tail fades instead)
                    auto act = [&] (double a, double b)
                    {
                        double v = 0; int c = 0;
                        for (int t = 0; t < pg.frames; ++t)
                        {
                            const double ts = BasicPitch::frameToSeconds (t);
                            if (ts >= a && ts < b && n.pitch >= 21 && n.pitch <= 108) { v += pg.noteAt (t, n.pitch - 21); ++c; }
                        }
                        return c ? v / c : 0.0;
                    };
                    const double beforeAct = act (cs - 0.25, cs - 0.02), afterAct = act (cs + 0.05, cs + 0.3);
                    if (afterAct < 0.6 * beforeAct || afterAct < 0.25) { n.end = cs; continue; }
                    auto first = n;
                    first.end = cs;
                    split.push_back (first);
                    n.start = cs;
                }
                split.push_back (n);
            }
            notes = split;
        }
        // drop short fragments (much shorter than a typical chord here)
        std::vector<double> lens;
        for (auto& n : notes) lens.push_back (n.end - n.start);
        const double med = median (lens);
        notes.erase (std::remove_if (notes.begin(), notes.end(), [&] (const WorkNote& n)
                                     { return n.end - n.start < 0.3 * med && n.amp < 0.4; }), notes.end());
        // notes that start together share one start time
        std::sort (notes.begin(), notes.end(), [] (auto& a, auto& b) { return a.start < b.start; });
        for (size_t i = 0; i < notes.size(); ++i)
            for (size_t j = i + 1; j < notes.size() && notes[j].start - notes[i].start < 0.06; ++j)
                notes[j].start = notes[i].start;
    }
    else
    {
        // phantom notes: the model sometimes predicts a weak note in silence just before a hit
        notes.erase (std::remove_if (notes.begin(), notes.end(), [&] (const WorkNote& n)
        {
            double lvl = -200;
            for (double t = n.start; t < n.start + 0.03; t += feat.hopSec) lvl = std::max (lvl, levelAt (feat, t));
            return lvl < feat.loud - 30.0 && ! hasOnsetNear (feat, n.start, 0.04, 0.2);
        }), notes.end());
        mergeFragments (notes, feat, std::max (0.04, 0.3 * sixteenth));
        removeGhosts (notes, 0.9, true);
        splitReattacks (notes, feat);
        snapStartsToOnsets (notes, feat, std::min (0.07, 0.65 * sixteenth));
        addMissedNotes (notes, feat, pg, sixteenth);
        if (isMonophonic (notes)) forceMono (notes, feat);
    }

    // ---- snap to the loop's grid ----
    const double startGrid = s.strictGrid ? 0.25 : 1.0 / 16.0;
    const double endGrid = s.strictGrid ? 0.125 : 1.0 / 32.0;
    std::vector<Note> out;
    std::vector<float> conf;
    for (auto& n : notes)
    {
        double st = std::round (n.start / spb / startGrid) * startGrid;
        double en = std::round (n.end / spb / endGrid) * endGrid;
        if (st < 0) st = 0;
        if (st >= r.lengthBeats - 1e-6) continue;
        en = std::min (std::max (en, st + endGrid), r.lengthBeats);
        out.push_back ({ st, en - st, n.pitch, (int) std::clamp (std::lround (60 + 60 * n.amp), 1L, 127L) });
        conf.push_back (n.conf * (n.snapped || r.kind == SoundKind::screech ? 1.0f : 0.85f));
    }
    // remove exact duplicates; single-line sounds can't overlap themselves
    {
        std::vector<size_t> order (out.size());
        std::iota (order.begin(), order.end(), 0);
        std::sort (order.begin(), order.end(), [&] (size_t a, size_t b) { return out[a].start != out[b].start ? out[a].start < out[b].start : out[a].pitch < out[b].pitch; });
        std::vector<Note> o2; std::vector<float> c2;
        for (auto i : order)
        {
            if (! o2.empty() && std::abs (o2.back().start - out[i].start) < 1e-6 && o2.back().pitch == out[i].pitch) continue;
            o2.push_back (out[i]); c2.push_back (conf[i]);
        }
        out = o2; conf = c2;
        if (r.kind != SoundKind::chords)
        {
            // keep one note per start (the most confident), trim overlaps
            std::vector<Note> o3; std::vector<float> c3;
            for (size_t i = 0; i < out.size(); ++i)
            {
                if (! o3.empty() && std::abs (o3.back().start - out[i].start) < 1e-6)
                {
                    if (conf[i] > c3.back()) { o3.back() = out[i]; c3.back() = conf[i]; }
                    continue;
                }
                o3.push_back (out[i]); c3.push_back (conf[i]);
            }
            for (size_t i = 0; i + 1 < o3.size(); ++i)
                if (o3[i].start + o3[i].length > o3[i + 1].start) o3[i].length = std::max (0.0625, o3[i + 1].start - o3[i].start);
            out = o3; conf = c3;
        }
    }

    // ---- loop voting: unsure notes take the answer from the same spot in a repeated bar ----
    for (int period = 1; period <= r.bars / 2; ++period)
    {
        if (r.bars % period != 0) continue;
        const double P = period * bpb;
        auto onsetsIn = [&] (int block)
        {
            std::set<long> v;
            for (auto& n : out) if (n.start >= block * P && n.start < (block + 1) * P) v.insert (std::lround ((n.start - block * P) * 4));
            return v;
        };
        const auto first = onsetsIn (0);
        bool repeats = ! first.empty();
        for (int b = 1; b < r.bars / period && repeats; ++b)
        {
            const auto o = onsetsIn (b);
            std::vector<long> both, either;
            std::set_intersection (first.begin(), first.end(), o.begin(), o.end(), std::back_inserter (both));
            std::set_union (first.begin(), first.end(), o.begin(), o.end(), std::back_inserter (either));
            repeats = ! either.empty() && (double) both.size() / either.size() >= 0.75;
        }
        if (! repeats) continue;
        for (size_t i = 0; i < out.size(); ++i)
        {
            if (conf[i] >= 0.6) continue;
            const double pos = std::fmod (out[i].start, P);
            std::map<int, double> votes;
            for (size_t j = 0; j < out.size(); ++j)
                if (j != i && conf[j] >= 0.6 && std::abs (std::fmod (out[j].start, P) - pos) < 1e-6) votes[out[j].pitch] += conf[j];
            if (votes.empty()) continue;
            const auto best = std::max_element (votes.begin(), votes.end(), [] (auto& a, auto& b) { return a.second < b.second; });
            if (r.kind == SoundKind::chords && votes.count (out[i].pitch) == 0) continue;   // chords: don't change chord notes
            out[i].pitch = best->first;
            conf[i] = 0.6f;
        }
        break;
    }

    r.notes = out;
    r.confidence = conf;
    r.lowConfidence = (int) std::count_if (conf.begin(), conf.end(), [] (float c) { return c < 0.5f; });
    r.rootPitchClass = rootPc;
    if (r.rootSource.empty() && rootPc < 0) r.rootSource = "";

    // waveform for display
    const int points = 1200;
    r.waveform.assign (points, 0.0f);
    for (size_t i = 0; i < x.size(); ++i)
    {
        auto& w = r.waveform[(size_t) std::min<size_t> (points - 1, i * points / x.size())];
        w = std::max (w, std::abs (x[i]));
    }
    r.ok = ! r.notes.empty();
    if (! r.ok) r.message = "No notes found. Try a higher Sensitivity or another Sound type.";
    return r;
}
} // namespace mc::audio
