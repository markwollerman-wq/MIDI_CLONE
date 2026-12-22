"""Exports Spotify's Basic Pitch ONNX model (Apache-2.0) into MIDI Clone's compact
binary format, read by Source/Audio/MiniOnnx.cpp.

Format (little endian):
  magic "MCNN", u32 version=1
  u32 numTensors; per tensor: str name, u8 dtype (0=float,1=int64), u32 rank, i64 dims[rank], data
  u32 numNodes;   per node: str op, u32 nIn, str inputs..., u32 nOut, str outputs...,
                  u32 nAttr, per attr: str name, u8 kind (0=int,1=float,2=ints,3=floats,4=string), payload
  u32 numGraphInputs, str..., u32 numGraphOutputs, str...
  str = u32 length + bytes
"""
import struct, sys, onnx
from onnx import numpy_helper, AttributeProto
import numpy as np

src, dst = sys.argv[1], sys.argv[2]
m = onnx.load(src)
g = m.graph
out = bytearray()
def u8(v): out.extend(struct.pack('<B', v))
def u32(v): out.extend(struct.pack('<I', v))
def i64(v): out.extend(struct.pack('<q', int(v)))
def f32(v): out.extend(struct.pack('<f', float(v)))
def s(v): b = v.encode(); u32(len(b)); out.extend(b)

out.extend(b'MCNN'); u32(1)
consts = list(g.initializer)
# Constant nodes become tensors too
const_nodes = [n for n in g.node if n.op_type == 'Constant']
u32(len(consts) + len(const_nodes))
def write_tensor(name, arr):
    s(name)
    if arr.dtype in (np.int64, np.int32, np.bool_):
        u8(1); arr = arr.astype(np.int64)
    else:
        u8(0); arr = arr.astype(np.float32)
    u32(arr.ndim)
    for d in arr.shape: i64(d)
    out.extend(arr.tobytes())
for t in consts: write_tensor(t.name, numpy_helper.to_array(t))
for n in const_nodes:
    write_tensor(n.output[0], numpy_helper.to_array(n.attribute[0].t))

nodes = [n for n in g.node if n.op_type != 'Constant']
u32(len(nodes))
for n in nodes:
    s(n.op_type)
    u32(len(n.input));  [s(x) for x in n.input]
    u32(len(n.output)); [s(x) for x in n.output]
    u32(len(n.attribute))
    for a in n.attribute:
        s(a.name)
        if a.type == AttributeProto.INT:      u8(0); i64(a.i)
        elif a.type == AttributeProto.FLOAT:  u8(1); f32(a.f)
        elif a.type == AttributeProto.INTS:   u8(2); u32(len(a.ints)); [i64(v) for v in a.ints]
        elif a.type == AttributeProto.FLOATS: u8(3); u32(len(a.floats)); [f32(v) for v in a.floats]
        elif a.type == AttributeProto.STRING: u8(4); s(a.s.decode())
        else: raise SystemExit(f"unsupported attribute {a.name} type {a.type} on {n.op_type}")
inits = {t.name for t in consts}
gin = [i.name for i in g.input if i.name not in inits]
u32(len(gin)); [s(x) for x in gin]
u32(len(g.output)); [s(o.name) for o in g.output]
open(dst, 'wb').write(out)
print(f"wrote {dst}: {len(out)} bytes, {len(nodes)} nodes, inputs {gin}, outputs {[o.name for o in g.output]}")
