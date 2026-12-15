#!/usr/bin/env python3
"""Makes gpu/shadps4/video_core/renderer_vulkan/hle/hle_eb50d1c7_gen.h: Uncharted 3's compute shader
eb50d1c7 as one C++ function per output column, for running it on the CPU (vk_shader_hle.cpp).

Input: the renderer's SPIR-V of the shader from the phone's shader cache
(files/home/.local/share/shadPS4/cache/<game>/0x00000000eb50d1c7_0.spv) and SPIRV-Cross:
  spirv-cross X.spv --cpp --output X.cpp ; spirv-cross X.spv --version 450 --no-es --output X.glsl
  python3 tools/hle/gen_eb50d1c7.py X.cpp X.glsl > .../hle_eb50d1c7_gen.h
The function reads the input words through In() (zero past the end, as robustBufferAccess2),
treats subgroupBroadcastFirst as identity (its waterfall loops run once for one thread) and
declares the SPIR-V undefined values (OpUndef) zero.
"""
import re
import sys

cpp, glsl = open(sys.argv[1]).read(), open(sys.argv[2]).read()
i = cpp.index('inline void main()')
j = cpp.index('{', i)
depth, k = 0, j
while True:
    if cpp[k] == '{':
        depth += 1
    elif cpp[k] == '}':
        depth -= 1
        if depth == 0:
            break
    k += 1
body = cpp[j + 1:k]
body = body.replace('gl_WorkGroupID.x', 'group_x').replace('gl_LocalInvocationID.x', 'local_x')
body = re.sub(r'ssbo_1\.data\[([^\]]+)\]', r'In(data, words, \1)', body)
body = body.replace('subgroupBroadcastFirst(', 'BroadcastFirst(')
# Qualified: <cmath>'s global overloads would make the plain names ambiguous.
body = re.sub(r'(?<![\w:.])(abs|cos|sin|sqrt|inversesqrt|min|max|fract|clamp|fma|uintBitsToFloat|floatBitsToUint|BroadcastFirst|In)\(', r'HleGlsl::\1(', body)
body = re.sub(r'imageStore\(cs_img0, ivec2\(uvec2\(([^,]+), (\d)u\)\), ', r'Store(out, \1, \2, ', body)
assert 'imageStore' not in body and 'ssbo_1' not in body
undef = re.findall(r'^(uint|int|float|bool) (_\d+);$', glsl[:glsl.index('void main()')], re.M)
types = {'uint': 'uint32_t', 'int': 'int32_t', 'float': 'float', 'bool': 'bool'}
sys.stdout.write('''// Generated from Uncharted 3's compute shader eb50d1c7 (the renderer's SPIR-V translation of its
// GCN code, through SPIRV-Cross's C++ output): one column of the 512x4 RGBA32F table it writes.
// Do not edit by hand: tools/hle/gen_eb50d1c7.py makes it from the shader cache SPIR-V.
#pragma once
#include "hle_glsl_shim.h"

namespace HleEb50d1c7 {
using namespace HleGlsl;
// data: the shader's input buffer (words); out: the 4 texels (rows 0-3) of column group_x*512+local_x.
inline void Column(const uint32_t* data, uint32_t words, uint32_t group_x, uint32_t local_x, vec4 out[4], bool written[4]) {
    // SPIR-V undefined values (OpUndef): never relied on; zero here.
''' + ''.join('    %s %s{};\n' % (types[t], n) for t, n in undef) +
'''#define Store(o, column, row, value) ((o)[row] = (value), written[row] = true, (void)(column))
''' + body + '''
#undef Store
}
} // namespace HleEb50d1c7
''')
