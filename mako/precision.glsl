// Bloodframe's own passes: half-precision arithmetic when built with FP16 (needs shaderFloat16),
// full precision otherwise. Coordinates always stay full precision.
#ifdef FP16
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#define real float16_t
#define real2 f16vec2
#define real3 f16vec3
#else
#define real float
#define real2 vec2
#define real3 vec3
#endif
layout(push_constant) uniform Params {
    ivec2 full; // frame size in pixels
    ivec2 grid; // guidance grid the released transport shader reads
    ivec2 dst;  // size of the image this pass writes
    ivec2 src;  // size of the image this pass reads
    int mode; int radius; float time; float pad;
} p;
