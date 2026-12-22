#pragma once
// A small, dependency-free runner for the exact set of ONNX operations used by
// Spotify's Basic Pitch model (exported by Tools/model/export_basic_pitch.py).
// Plain C++17, so the plugin needs no ONNX Runtime or other libraries.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mc::nn
{
struct Tensor
{
    std::vector<int64_t> shape;
    std::vector<float> f;      // float data (when !isInt)
    std::vector<int64_t> i;    // integer data (when isInt)
    bool isInt = false;

    int64_t size() const;
    int rank() const { return (int) shape.size(); }
};

struct Attr
{
    int kind = 0;   // 0 int, 1 float, 2 ints, 3 floats, 4 string
    int64_t iv = 0;
    float fv = 0.0f;
    std::vector<int64_t> ints;
    std::vector<float> floats;
    std::string str;
};

struct Node
{
    std::string op;
    std::vector<std::string> inputs, outputs;
    std::map<std::string, Attr> attrs;
};

class Graph
{
public:
    // Loads the exported model bytes. Returns false (and sets error) if they can't be read.
    bool load (const void* data, size_t size);
    const std::string& lastError() const { return error; }

    // Runs the graph on one input tensor; returns the graph outputs in model order.
    std::vector<Tensor> run (const Tensor& input) const;
    const std::vector<std::string>& outputNames() const { return outputs; }

private:
    std::map<std::string, Tensor> constants;
    std::vector<Node> nodes;
    std::vector<std::string> inputs, outputs;
    std::string error;
};
} // namespace mc::nn
