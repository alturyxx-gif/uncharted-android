// The GLSL built-ins and types used by SPIRV-Cross's C++ output of translated GCN compute shaders,
// for running such a shader's math on the CPU (vk_cpu_compute_hle.cpp). Results follow the SPIR-V:
// no contraction of multiply-adds the shader did not fuse (its arithmetic is NoContraction).
#pragma once
#include <bit>
#include <cmath>
#include <cstdint>
#pragma clang fp contract(off)

namespace HleGlsl {
struct vec4 {
    float x = 0, y = 0, z = 0, w = 0;
    vec4() = default;
    vec4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
};
struct uvec2 { uint32_t x = 0, y = 0; uvec2() = default; uvec2(uint32_t a, uint32_t b) : x(a), y(b) {} };
struct ivec2 { int32_t x = 0, y = 0; ivec2() = default; explicit ivec2(uvec2 v) : x(int32_t(v.x)), y(int32_t(v.y)) {} };
struct uvec4 { uint32_t x = 0, y = 0, z = 0, w = 0; };

inline float uintBitsToFloat(uint32_t v) { return std::bit_cast<float>(v); }
inline uint32_t floatBitsToUint(float v) { return std::bit_cast<uint32_t>(v); }
inline float inversesqrt(float v) { return 1.0f / std::sqrt(v); }
inline float fma(float a, float b, float c) { return std::fma(a, b, c); }
// GCN's v_min/v_max_f32 and Adreno's return the other operand for a NaN, like fmin/fmax.
inline float min(float a, float b) { return std::fmin(a, b); }
inline float max(float a, float b) { return std::fmax(a, b); }
inline uint32_t min(uint32_t a, uint32_t b) { return a < b ? a : b; }
inline uint32_t max(uint32_t a, uint32_t b) { return a > b ? a : b; }
inline int32_t min(int32_t a, int32_t b) { return a < b ? a : b; }
inline int32_t max(int32_t a, int32_t b) { return a > b ? a : b; }
inline float sqrt(float v) { return std::sqrt(v); }
inline float abs(float v) { return std::fabs(v); }
inline float sin(float v) { return std::sin(v); }
inline float cos(float v) { return std::cos(v); }
inline float fract(float v) { return v - std::floor(v); }
inline float clamp(float v, float lo, float hi) { return std::fmin(std::fmax(v, lo), hi); }
// Reads of the input buffer: zero past its end, as robustBufferAccess2 gives the GPU shader.
inline uint32_t In(const uint32_t* data, uint32_t words, uint32_t index) { return index < words ? data[index] : 0u; }
// One thread at a time: the first active lane is this one (waterfall loops run once).
template <typename T> inline T BroadcastFirst(T v) { return v; }
} // namespace HleGlsl
