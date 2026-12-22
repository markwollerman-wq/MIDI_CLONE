#include "MiniOnnx.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>

namespace mc::nn
{
int64_t Tensor::size() const
{
    int64_t n = 1;
    for (auto d : shape) n *= d;
    return n;
}

namespace
{
// ---------------------------------------------------------------- reading
struct Reader
{
    const uint8_t* p;
    const uint8_t* end;
    template <typename T> T get()
    {
        if (p + sizeof (T) > end) throw std::runtime_error ("model file is truncated");
        T v; std::memcpy (&v, p, sizeof (T)); p += sizeof (T); return v;
    }
    std::string str()
    {
        const auto n = get<uint32_t>();
        if (p + n > end) throw std::runtime_error ("model file is truncated");
        std::string s ((const char*) p, n); p += n; return s;
    }
};

// ---------------------------------------------------------------- helpers
std::vector<int64_t> stridesOf (const std::vector<int64_t>& shape)
{
    std::vector<int64_t> s (shape.size(), 1);
    for (int k = (int) shape.size() - 2; k >= 0; --k) s[(size_t) k] = s[(size_t) k + 1] * shape[(size_t) k + 1];
    return s;
}

int64_t normAxis (int64_t a, int rank) { return a < 0 ? a + rank : a; }

std::vector<int64_t> intsOf (const Tensor& t)
{
    if (t.isInt) return t.i;
    std::vector<int64_t> v;
    for (float x : t.f) v.push_back ((int64_t) x);
    return v;
}

double valueAt (const Tensor& t, int64_t idx) { return t.isInt ? (double) t.i[(size_t) idx] : (double) t.f[(size_t) idx]; }

Tensor makeLike (bool isInt, std::vector<int64_t> shape)
{
    Tensor t;
    t.isInt = isInt;
    t.shape = std::move (shape);
    if (isInt) t.i.assign ((size_t) t.size(), 0);
    else       t.f.assign ((size_t) t.size(), 0.0f);
    return t;
}

// numpy-style broadcasting for any number of inputs
std::vector<int64_t> broadcastShape (const std::vector<const Tensor*>& ts)
{
    int rank = 0;
    for (auto* t : ts) rank = std::max (rank, t->rank());
    std::vector<int64_t> out ((size_t) rank, 1);
    for (auto* t : ts)
        for (int k = 0; k < t->rank(); ++k)
        {
            const auto d = t->shape[(size_t) k];
            auto& o = out[(size_t) (rank - t->rank() + k)];
            if (d != 1) { if (o != 1 && o != d) throw std::runtime_error ("shapes can't broadcast"); o = d; }
        }
    return out;
}

// index into t for a flat output index under broadcasting
struct BIndex
{
    std::vector<int64_t> outStrides, inStrides;   // inStrides 0 for broadcast dims
    BIndex (const std::vector<int64_t>& outShape, const Tensor& t)
    {
        outStrides = stridesOf (outShape);
        const int rank = (int) outShape.size();
        inStrides.assign ((size_t) rank, 0);
        const auto ts = stridesOf (t.shape);
        for (int k = 0; k < t.rank(); ++k)
        {
            const int ok = rank - t.rank() + k;
            inStrides[(size_t) ok] = t.shape[(size_t) k] == 1 ? 0 : ts[(size_t) k];
        }
    }
    int64_t map (int64_t flat) const
    {
        int64_t idx = 0;
        for (size_t k = 0; k < outStrides.size(); ++k)
        {
            const int64_t c = flat / outStrides[k];
            flat -= c * outStrides[k];
            idx += c * inStrides[k];
        }
        return idx;
    }
};

Tensor elementwise2 (const Tensor& a, const Tensor& b, const std::function<double (double, double)>& fn, bool forceFloat = false,
                     bool boolOut = false)
{
    const auto shape = broadcastShape ({ &a, &b });
    const bool intOut = boolOut || (! forceFloat && a.isInt && b.isInt);
    Tensor out = makeLike (intOut, shape);
    const BIndex ia (shape, a), ib (shape, b);
    const int64_t n = out.size();
    const bool same = a.shape == shape && b.shape == shape;
    for (int64_t k = 0; k < n; ++k)
    {
        const double r = fn (valueAt (a, same ? k : ia.map (k)), valueAt (b, same ? k : ib.map (k)));
        if (intOut) out.i[(size_t) k] = (int64_t) r; else out.f[(size_t) k] = (float) r;
    }
    return out;
}

Tensor unary (const Tensor& a, const std::function<double (double)>& fn, bool keepInt = true)
{
    Tensor out = makeLike (a.isInt && keepInt, a.shape);
    for (int64_t k = 0; k < a.size(); ++k)
    {
        const double r = fn (valueAt (a, k));
        if (out.isInt) out.i[(size_t) k] = (int64_t) r; else out.f[(size_t) k] = (float) r;
    }
    return out;
}

const Attr* attr (const Node& n, const char* name)
{
    auto it = n.attrs.find (name);
    return it == n.attrs.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------- operations
Tensor opReshape (const Tensor& x, const Tensor& shapeT)
{
    auto want = intsOf (shapeT);
    int64_t known = 1, infer = -1;
    for (size_t k = 0; k < want.size(); ++k)
    {
        if (want[k] == 0) want[k] = x.shape[k];
        if (want[k] == -1) infer = (int64_t) k; else known *= want[k];
    }
    if (infer >= 0) want[(size_t) infer] = x.size() / std::max<int64_t> (1, known);
    Tensor out = x;
    out.shape = want;
    return out;
}

Tensor opUnsqueeze (const Tensor& x, const Tensor& axesT)
{
    auto axes = intsOf (axesT);
    const int outRank = x.rank() + (int) axes.size();
    for (auto& a : axes) a = normAxis (a, outRank);
    std::sort (axes.begin(), axes.end());
    std::vector<int64_t> shape;
    size_t src = 0;
    for (int k = 0; k < outRank; ++k)
    {
        if (std::find (axes.begin(), axes.end(), k) != axes.end()) shape.push_back (1);
        else shape.push_back (x.shape[src++]);
    }
    Tensor out = x;
    out.shape = shape;
    return out;
}

Tensor opTranspose (const Tensor& x, const std::vector<int64_t>& perm)
{
    std::vector<int64_t> shape;
    for (auto p : perm) shape.push_back (x.shape[(size_t) p]);
    Tensor out = makeLike (x.isInt, shape);
    const auto inS = stridesOf (x.shape), outS = stridesOf (shape);
    const int rank = x.rank();
    std::vector<int64_t> idx ((size_t) rank, 0);
    const int64_t n = out.size();
    for (int64_t k = 0; k < n; ++k)
    {
        int64_t rem = k, src = 0;
        for (int d = 0; d < rank; ++d)
        {
            const int64_t c = rem / outS[(size_t) d];
            rem -= c * outS[(size_t) d];
            src += c * inS[(size_t) perm[(size_t) d]];
        }
        if (x.isInt) out.i[(size_t) k] = x.i[(size_t) src]; else out.f[(size_t) k] = x.f[(size_t) src];
    }
    return out;
}

Tensor opConcat (const std::vector<const Tensor*>& xs, int64_t axis)
{
    const int rank = xs.front()->rank();
    axis = normAxis (axis, rank);
    auto shape = xs.front()->shape;
    shape[(size_t) axis] = 0;
    bool isInt = true;
    for (auto* t : xs) { shape[(size_t) axis] += t->shape[(size_t) axis]; isInt = isInt && t->isInt; }
    Tensor out = makeLike (isInt, shape);
    int64_t outer = 1, inner = 1;
    for (int k = 0; k < axis; ++k) outer *= shape[(size_t) k];
    for (int k = (int) axis + 1; k < rank; ++k) inner *= shape[(size_t) k];
    int64_t offset = 0;
    for (auto* t : xs)
    {
        const int64_t chunk = t->shape[(size_t) axis] * inner;
        for (int64_t o = 0; o < outer; ++o)
            for (int64_t c = 0; c < chunk; ++c)
            {
                const int64_t dst = o * shape[(size_t) axis] * inner + offset + c;
                const int64_t src = o * chunk + c;
                if (isInt) out.i[(size_t) dst] = t->isInt ? t->i[(size_t) src] : (int64_t) t->f[(size_t) src];
                else       out.f[(size_t) dst] = (float) valueAt (*t, src);
            }
        offset += chunk;
    }
    return out;
}

Tensor opSlice (const Tensor& x, const Tensor& startsT, const Tensor& endsT, const Tensor* axesT)
{
    const auto starts = intsOf (startsT), ends = intsOf (endsT);
    std::vector<int64_t> axes;
    if (axesT) axes = intsOf (*axesT);
    else for (size_t k = 0; k < starts.size(); ++k) axes.push_back ((int64_t) k);

    std::vector<int64_t> lo ((size_t) x.rank(), 0), shape = x.shape;
    for (size_t k = 0; k < axes.size(); ++k)
    {
        const auto a = (size_t) normAxis (axes[k], x.rank());
        const int64_t dim = x.shape[a];
        int64_t s = starts[k], e = ends[k];
        if (s < 0) s += dim;
        if (e < 0) e += dim;
        s = std::clamp<int64_t> (s, 0, dim);
        e = std::clamp<int64_t> (e, 0, dim);
        lo[a] = s;
        shape[a] = std::max<int64_t> (0, e - s);
    }
    Tensor out = makeLike (x.isInt, shape);
    const auto inS = stridesOf (x.shape), outS = stridesOf (shape);
    for (int64_t k = 0; k < out.size(); ++k)
    {
        int64_t rem = k, src = 0;
        for (int d = 0; d < x.rank(); ++d)
        {
            const int64_t c = rem / outS[(size_t) d];
            rem -= c * outS[(size_t) d];
            src += (c + lo[(size_t) d]) * inS[(size_t) d];
        }
        if (x.isInt) out.i[(size_t) k] = x.i[(size_t) src]; else out.f[(size_t) k] = x.f[(size_t) src];
    }
    return out;
}

Tensor opPad (const Tensor& x, const Tensor& padsT, bool reflect)
{
    const auto pads = intsOf (padsT);
    const int rank = x.rank();
    std::vector<int64_t> shape ((size_t) rank), before ((size_t) rank);
    for (int k = 0; k < rank; ++k)
    {
        before[(size_t) k] = pads[(size_t) k];
        shape[(size_t) k] = x.shape[(size_t) k] + pads[(size_t) k] + pads[(size_t) (k + rank)];
    }
    Tensor out = makeLike (x.isInt, shape);
    const auto inS = stridesOf (x.shape), outS = stridesOf (shape);
    for (int64_t k = 0; k < out.size(); ++k)
    {
        int64_t rem = k, src = 0;
        bool inside = true;
        for (int d = 0; d < rank; ++d)
        {
            const int64_t c = rem / outS[(size_t) d];
            rem -= c * outS[(size_t) d];
            int64_t s = c - before[(size_t) d];
            const int64_t dim = x.shape[(size_t) d];
            if (s < 0 || s >= dim)
            {
                if (! reflect || dim == 1) { if (reflect) s = 0; else { inside = false; break; } }
                else
                {
                    const int64_t period = 2 * (dim - 1);
                    s = ((s % period) + period) % period;
                    if (s >= dim) s = period - s;
                }
            }
            src += s * inS[(size_t) d];
        }
        if (! inside) continue;
        if (x.isInt) out.i[(size_t) k] = x.i[(size_t) src]; else out.f[(size_t) k] = x.f[(size_t) src];
    }
    return out;
}

// 2D convolution, NCHW, group 1
Tensor opConv (const Tensor& x, const Tensor& w, const Tensor* b, const Node& n)
{
    std::vector<int64_t> strides { 1, 1 }, pads { 0, 0, 0, 0 };
    if (auto* a = attr (n, "strides")) strides = a->ints;
    if (auto* a = attr (n, "pads")) pads = a->ints;
    if (auto* a = attr (n, "group")) if (a->iv != 1) throw std::runtime_error ("grouped conv not supported");
    if (x.rank() != 4) throw std::runtime_error ("conv expects 4D input");

    const int64_t N = x.shape[0], C = x.shape[1], H = x.shape[2], W = x.shape[3];
    const int64_t M = w.shape[0], KH = w.shape[2], KW = w.shape[3];
    const int64_t sh = strides[0], sw = strides[1];
    const int64_t pt = pads[0], pl = pads[1], pb = pads[2], pr = pads[3];
    const int64_t OH = (H + pt + pb - KH) / sh + 1, OW = (W + pl + pr - KW) / sw + 1;

    Tensor out = makeLike (false, { N, M, OH, OW });
    const float* X = x.f.data();
    const float* Wt = w.f.data();
    float* Y = out.f.data();

    for (int64_t nn = 0; nn < N; ++nn)
        for (int64_t m = 0; m < M; ++m)
        {
            float* y = Y + ((nn * M + m) * OH) * OW;
            const float bias = b ? b->f[(size_t) m] : 0.0f;
            for (int64_t k = 0; k < OH * OW; ++k) y[k] = bias;
            for (int64_t c = 0; c < C; ++c)
            {
                const float* xc = X + ((nn * C + c) * H) * W;
                const float* wc = Wt + ((m * C + c) * KH) * KW;
                for (int64_t kh = 0; kh < KH; ++kh)
                    for (int64_t oh = 0; oh < OH; ++oh)
                    {
                        const int64_t ih = oh * sh - pt + kh;
                        if (ih < 0 || ih >= H) continue;
                        const float* xr = xc + ih * W;
                        float* yr = y + oh * OW;
                        const float* wr = wc + kh * KW;
                        for (int64_t kw = 0; kw < KW; ++kw)
                        {
                            const float wv = wr[kw];
                            if (wv == 0.0f) continue;
                            // output columns whose input column is inside the image
                            int64_t owStart = 0, owEnd = OW;
                            const int64_t off = kw - pl;
                            if (off < 0) owStart = (-off + sw - 1) / sw;
                            if (W - 1 - off < 0) continue;
                            owEnd = std::min<int64_t> (OW, (W - 1 - off) / sw + 1);
                            if (sw == 1)
                            {
                                const float* xs = xr + off;
                                for (int64_t ow = owStart; ow < owEnd; ++ow) yr[ow] += wv * xs[ow];
                            }
                            else
                                for (int64_t ow = owStart; ow < owEnd; ++ow) yr[ow] += wv * xr[ow * sw + off];
                        }
                    }
            }
        }
    return out;
}

Tensor opReduce (const Tensor& x, std::vector<int64_t> axes, bool keep, int kind)   // 0 sum, 1 min, 2 max
{
    const int rank = x.rank();
    if (axes.empty()) for (int k = 0; k < rank; ++k) axes.push_back (k);
    for (auto& a : axes) a = normAxis (a, rank);
    std::vector<int64_t> keptShape = x.shape;
    for (auto a : axes) keptShape[(size_t) a] = 1;
    Tensor out = makeLike (x.isInt, keptShape);
    const double init = kind == 0 ? 0.0 : (kind == 1 ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity());
    std::vector<double> acc ((size_t) out.size(), init);
    const auto inS = stridesOf (x.shape), outS = stridesOf (keptShape);
    for (int64_t k = 0; k < x.size(); ++k)
    {
        int64_t rem = k, dst = 0;
        for (int d = 0; d < rank; ++d)
        {
            const int64_t c = rem / inS[(size_t) d];
            rem -= c * inS[(size_t) d];
            if (keptShape[(size_t) d] != 1 || x.shape[(size_t) d] == 1) dst += c * outS[(size_t) d];
        }
        const double v = valueAt (x, k);
        auto& a = acc[(size_t) dst];
        a = kind == 0 ? a + v : (kind == 1 ? std::min (a, v) : std::max (a, v));
    }
    for (int64_t k = 0; k < out.size(); ++k)
        if (out.isInt) out.i[(size_t) k] = (int64_t) acc[(size_t) k]; else out.f[(size_t) k] = (float) acc[(size_t) k];
    if (! keep)
    {
        std::vector<int64_t> s;
        for (int d = 0; d < rank; ++d)
            if (std::find (axes.begin(), axes.end(), d) == axes.end()) s.push_back (x.shape[(size_t) d]);
        out.shape = s;
    }
    return out;
}
} // namespace

bool Graph::load (const void* data, size_t size)
{
    try
    {
        Reader r { (const uint8_t*) data, (const uint8_t*) data + size };
        char magic[4];
        for (char& c : magic) c = (char) r.get<uint8_t>();
        if (std::memcmp (magic, "MCNN", 4) != 0) throw std::runtime_error ("not a MIDI Clone model file");
        if (r.get<uint32_t>() != 1) throw std::runtime_error ("unknown model version");

        const auto nt = r.get<uint32_t>();
        for (uint32_t k = 0; k < nt; ++k)
        {
            Tensor t;
            const auto name = r.str();
            t.isInt = r.get<uint8_t>() == 1;
            const auto rank = r.get<uint32_t>();
            for (uint32_t d = 0; d < rank; ++d) t.shape.push_back (r.get<int64_t>());
            const auto n = (size_t) t.size();
            if (t.isInt) { t.i.resize (n); for (auto& v : t.i) v = r.get<int64_t>(); }
            else         { t.f.resize (n); for (auto& v : t.f) v = r.get<float>(); }
            constants[name] = std::move (t);
        }
        const auto nn = r.get<uint32_t>();
        for (uint32_t k = 0; k < nn; ++k)
        {
            Node node;
            node.op = r.str();
            const auto ni = r.get<uint32_t>(); for (uint32_t j = 0; j < ni; ++j) node.inputs.push_back (r.str());
            const auto no = r.get<uint32_t>(); for (uint32_t j = 0; j < no; ++j) node.outputs.push_back (r.str());
            const auto na = r.get<uint32_t>();
            for (uint32_t j = 0; j < na; ++j)
            {
                const auto name = r.str();
                Attr a;
                a.kind = r.get<uint8_t>();
                switch (a.kind)
                {
                    case 0: a.iv = r.get<int64_t>(); break;
                    case 1: a.fv = r.get<float>(); break;
                    case 2: { const auto c = r.get<uint32_t>(); for (uint32_t q = 0; q < c; ++q) a.ints.push_back (r.get<int64_t>()); break; }
                    case 3: { const auto c = r.get<uint32_t>(); for (uint32_t q = 0; q < c; ++q) a.floats.push_back (r.get<float>()); break; }
                    case 4: a.str = r.str(); break;
                    default: throw std::runtime_error ("unknown attribute kind");
                }
                node.attrs[name] = a;
            }
            nodes.push_back (std::move (node));
        }
        const auto gi = r.get<uint32_t>(); for (uint32_t j = 0; j < gi; ++j) inputs.push_back (r.str());
        const auto go = r.get<uint32_t>(); for (uint32_t j = 0; j < go; ++j) outputs.push_back (r.str());
        return true;
    }
    catch (const std::exception& e)
    {
        error = e.what();
        return false;
    }
}

std::vector<Tensor> Graph::run (const Tensor& input) const
{
    std::map<std::string, Tensor> vals;
    vals[inputs.front()] = input;
    auto get = [&] (const std::string& name) -> const Tensor&
    {
        auto it = vals.find (name);
        if (it != vals.end()) return it->second;
        auto ct = constants.find (name);
        if (ct != constants.end()) return ct->second;
        throw std::runtime_error ("missing tensor " + name);
    };
    auto opt = [&] (const Node& n, size_t k) -> const Tensor*
    { return k < n.inputs.size() && ! n.inputs[k].empty() ? &get (n.inputs[k]) : nullptr; };

    for (const auto& n : nodes)
    {
        const auto& op = n.op;
        Tensor out;
        if (op == "Reshape")        out = opReshape (get (n.inputs[0]), get (n.inputs[1]));
        else if (op == "Unsqueeze") out = opUnsqueeze (get (n.inputs[0]), get (n.inputs[1]));
        else if (op == "Transpose") out = opTranspose (get (n.inputs[0]), attr (n, "perm")->ints);
        else if (op == "Concat")
        {
            std::vector<const Tensor*> xs;
            for (auto& in : n.inputs) xs.push_back (&get (in));
            out = opConcat (xs, attr (n, "axis")->iv);
        }
        else if (op == "Slice")     out = opSlice (get (n.inputs[0]), get (n.inputs[1]), get (n.inputs[2]), opt (n, 3));
        else if (op == "Pad")
        {
            const auto* m = attr (n, "mode");
            out = opPad (get (n.inputs[0]), get (n.inputs[1]), m != nullptr && m->str == "reflect");
        }
        else if (op == "Conv")      out = opConv (get (n.inputs[0]), get (n.inputs[1]), opt (n, 2), n);
        else if (op == "Neg")       out = unary (get (n.inputs[0]), [] (double v) { return -v; });
        else if (op == "Relu")      out = unary (get (n.inputs[0]), [] (double v) { return v > 0 ? v : 0; });
        else if (op == "Sigmoid")   out = unary (get (n.inputs[0]), [] (double v) { return 1.0 / (1.0 + std::exp (-v)); }, false);
        else if (op == "Sqrt")      out = unary (get (n.inputs[0]), [] (double v) { return std::sqrt (v); }, false);
        else if (op == "Log")       out = unary (get (n.inputs[0]), [] (double v) { return std::log (v); }, false);
        else if (op == "Mul")       out = elementwise2 (get (n.inputs[0]), get (n.inputs[1]), [] (double a, double b) { return a * b; });
        else if (op == "Add")       out = elementwise2 (get (n.inputs[0]), get (n.inputs[1]), [] (double a, double b) { return a + b; });
        else if (op == "Sub")       out = elementwise2 (get (n.inputs[0]), get (n.inputs[1]), [] (double a, double b) { return a - b; });
        else if (op == "Div")
        {
            const auto& a = get (n.inputs[0]); const auto& b = get (n.inputs[1]);
            const bool ints = a.isInt && b.isInt;
            out = elementwise2 (a, b, [ints] (double x, double y) { return ints ? std::trunc (x / y) : x / y; });
        }
        else if (op == "Equal")     out = elementwise2 (get (n.inputs[0]), get (n.inputs[1]), [] (double a, double b) { return a == b ? 1.0 : 0.0; }, false, true);
        else if (op == "Where")
        {
            const auto& c = get (n.inputs[0]); const auto& a = get (n.inputs[1]); const auto& b = get (n.inputs[2]);
            const auto shape = broadcastShape ({ &c, &a, &b });
            out = makeLike (a.isInt && b.isInt, shape);
            const BIndex ic (shape, c), ia (shape, a), ib (shape, b);
            for (int64_t k = 0; k < out.size(); ++k)
            {
                const double v = valueAt (c, ic.map (k)) != 0.0 ? valueAt (a, ia.map (k)) : valueAt (b, ib.map (k));
                if (out.isInt) out.i[(size_t) k] = (int64_t) v; else out.f[(size_t) k] = (float) v;
            }
        }
        else if (op == "Cast")
        {
            const auto to = attr (n, "to")->iv;
            const auto& x = get (n.inputs[0]);
            const bool toInt = to == 6 || to == 7 || to == 9;
            out = makeLike (toInt, x.shape);
            for (int64_t k = 0; k < x.size(); ++k)
            {
                const double v = valueAt (x, k);
                if (toInt) out.i[(size_t) k] = (int64_t) std::trunc (v); else out.f[(size_t) k] = (float) v;
            }
        }
        else if (op == "Shape")
        {
            const auto& x = get (n.inputs[0]);
            out = makeLike (true, { (int64_t) x.rank() });
            out.i = x.shape;
        }
        else if (op == "ReduceSum" || op == "ReduceMin" || op == "ReduceMax")
        {
            std::vector<int64_t> axes;
            if (auto* a = attr (n, "axes")) axes = a->ints;
            else if (auto* t = opt (n, 1)) axes = intsOf (*t);
            const auto* kd = attr (n, "keepdims");
            const bool keep = kd == nullptr || kd->iv != 0;
            const int kind = op == "ReduceSum" ? 0 : (op == "ReduceMin" ? 1 : 2);
            const auto* noop = attr (n, "noop_with_empty_axes");
            if (axes.empty() && noop != nullptr && noop->iv != 0) out = get (n.inputs[0]);
            else out = opReduce (get (n.inputs[0]), axes, keep, kind);
        }
        else throw std::runtime_error ("unsupported op " + op);

        vals[n.outputs.front()] = std::move (out);
    }

    std::vector<Tensor> result;
    for (auto& o : outputs) result.push_back (get (o));
    return result;
}
} // namespace mc::nn
