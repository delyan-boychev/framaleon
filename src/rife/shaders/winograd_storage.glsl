// How the Winograd steps store their values: FP32, or FP16 when compiled with HALF. They always calculate in FP32.
#ifdef HALF
#define STORED uvec2
vec4 fromStored(uvec2 value) { return unpackTexel(value); }
uvec2 toStored(vec4 value) { return packTexel(value); }
#else
#define STORED vec4
vec4 fromStored(vec4 value) { return value; }
vec4 toStored(vec4 value) { return value; }
#endif
