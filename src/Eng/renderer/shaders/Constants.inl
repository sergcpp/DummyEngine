const float MAX_DIST = 3.402823466e+30f;

// Resolution of frustum item grid
const uint ITEM_GRID_RES_X = 16;
const uint ITEM_GRID_RES_Y = 8;
const uint ITEM_GRID_RES_Z = 24;

const uint ITEM_CELLS_COUNT = (ITEM_GRID_RES_X * ITEM_GRID_RES_Y * ITEM_GRID_RES_Z);

const uint MAX_LIGHTS_PER_CELL = 255;
const uint MAX_DECALS_PER_CELL = 255;
const uint MAX_PROBES_PER_CELL = 8;
const uint MAX_ELLIPSES_PER_CELL = 16;
const uint MAX_ITEMS_PER_CELL = 255;

// Attribute location
const uint VTX_POS_LOC = 0;
const uint VTX_NOR_LOC = 1;
const uint VTX_TAN_LOC = 2;
const uint VTX_UV1_LOC = 3;
const uint VTX_AUX_LOC = 4;
const uint VTX_PRE_LOC = 5; // vertex position in previous frame

// Binding slots
const uint BIND_MAT_TEX0 = 0;
const uint BIND_MAT_TEX1 = 1;
const uint BIND_MAT_TEX2 = 2;
const uint BIND_MAT_TEX3 = 3;
const uint BIND_MAT_TEX4 = 4;
const uint BIND_MAT_TEX5 = 5;
const uint BIND_SHAD_TEX = 6;
const uint BIND_SSAO_TEX_SLOT = 7;
const uint BIND_BRDF_LUT = 8;
const uint BIND_LIGHT_BUF = 9;
const uint BIND_DECAL_BUF = 10;
const uint BIND_CELLS_BUF = 11;
const uint BIND_ITEMS_BUF = 12;
const uint BIND_INST_BUF = 13;
const uint BIND_INST_NDX_BUF = 14;
const uint BIND_MATERIALS_BUF = 15;
const uint BIND_DECAL_TEX = 16;
const uint BIND_LMAP_SH = 17;
const uint BIND_ENV_TEX = 21;
const uint BIND_NOISE_TEX = 22;

const uint BIND_SET_SCENETEXTURES = 1;
const uint BIND_BINDLESS_TEX = 0;   // shares slot with material slot 0
const uint BIND_SCENE_SAMPLERS = 1; // shares slot with material slot 1

const uint BIND_BASE0_TEX = 0;
const uint BIND_BASE1_TEX = 1;
const uint BIND_BASE2_TEX = 2;

const uint REN_U_BASE_INSTANCE_LOC = 2;

const uint BIND_UB_SHARED_DATA_BUF = 23;
const uint BIND_PUSH_CONSTANT_BUF = 24;

// Shader output location
const uint LOC_OUT_COLOR = 0;
const uint LOC_OUT_NORM = 1;
const uint LOC_OUT_SPEC = 2;
const uint LOC_OUT_VELO = 3;
const uint LOC_OUT_ALBEDO = 0;

// Ray type
const uint RAY_TYPE_CAMERA = 0;
const uint RAY_TYPE_DIFFUSE = 1;
const uint RAY_TYPE_SPECULAR = 2;
const uint RAY_TYPE_REFRACTION = 3;
const uint RAY_TYPE_SHADOW = 4;
const uint RAY_TYPE_VOLUME = 5;

// Light
const uint LIGHT_TYPE_SPHERE = 0;
const uint LIGHT_TYPE_RECT = 1;
const uint LIGHT_TYPE_DISK = 2;
const uint LIGHT_TYPE_LINE = 3;
const uint LIGHT_TYPE_TRI = 4;

const uint LIGHT_TYPE_BITS = 0x7;
const uint LIGHT_PORTAL_BIT = (1 << 3);
const uint LIGHT_DIFFUSE_BIT = (1 << 4);
const uint LIGHT_SPECULAR_BIT = (1 << 5);
const uint LIGHT_VOLUME_BIT = (1 << 6);
const uint LIGHT_DOUBLESIDED_BIT = (1 << 7);

// Stencil
const uint STENCIL_DYNAMIC_BIT = (1 << 0);
const uint STENCIL_EMISSIVE_BIT = (1 << 1);
const uint STENCIL_TRANSPARENT_BIT = (1 << 2);

// Shadow resolution
const uint SHADOWMAP_RES_PC = 8192;
const uint SHADOWMAP_RES_ANDROID = 4096;

const uint SHADOWMAP_RES = SHADOWMAP_RES_PC;

// Shadow cascades definition
const float SHADOWMAP_CASCADE0_DIST = 10.0f;
const float SHADOWMAP_CASCADE1_DIST = 24.0f;
const float SHADOWMAP_CASCADE2_DIST = 48.0f;
const uint SHADOWMAP_CASCADE_SOFT = 0;

const uint MAX_OBJ_COUNT = 4194304;
const uint MAX_TEX_COUNT = 262144;

const uint MAX_TEX_PER_MATERIAL = 6;
const uint MAT_TEX_BASECOLOR = 0;
const uint MAT_TEX_NORMALMAP = 1;
const uint MAT_TEX_ROUGHNESS = 2;
const uint MAT_TEX_METALLIC = 3;
const uint MAT_TEX_ALPHA = 4;
const uint MAT_TEX_EMISSION = 5;
const uint MAX_MATERIALS_COUNT = 262144;

const uint MAX_INSTANCES_TOTAL = 262144;
const uint MAX_SHADOWMAPS_TOTAL = 64;
const uint MAX_PROBES_TOTAL = 32;
const uint MAX_ELLIPSES_TOTAL = 64;
const uint MAX_PORTALS_TOTAL = 64;
const uint MAX_SKIN_XFORMS_TOTAL = 65536 / 4;
const uint MAX_SKIN_REGIONS_TOTAL = 262144 / 4;
const uint MAX_SKIN_VERTICES_TOTAL = 1048576 / 4;
const uint MAX_SHAPE_KEYS_TOTAL = 1024;

const uint MAX_SHADOW_BATCHES = 262144;
const uint MAX_MAIN_BATCHES = 262144;

const uint MAX_LIGHTS_TOTAL = 4096;
const uint MAX_DECALS_TOTAL = 4096;
const uint MAX_ITEMS_TOTAL = (1u << 16u);

const uint MAX_RT_GEO_INSTANCES = 32768;
const uint MAX_RT_OBJ_INSTANCES_GI = 2048;
const uint MAX_RT_OBJ_INSTANCES_TOTAL = 4096;
const uint MAX_RT_TLAS_NODES = 8192; // (4096 + 2048 + 1024 + ...)

const uint DECALS_BUF_STRIDE = 7;
const uint CWBVH_NODE_BUF_STRIDE = 5;  // 80 B compact wide BVH nodes (see Eng::gpu_cwbvh_node_t)
const uint SWRT_MESH_INSTANCE_BUF_STRIDE = 7;
const uint HWRT_MESH_INSTANCE_BUF_STRIDE = 4;

const uint PROBE_VOLUME_RES_X = 32;
const uint PROBE_VOLUME_RES_Y = 16;
const uint PROBE_VOLUME_RES_Z = 32;
const uint PROBE_VOLUMES_COUNT = 6;
const uint PROBE_TOTAL_RAYS_COUNT = 128;
const uint PROBE_FIXED_RAYS_COUNT = 32;
const uint PROBE_SHADED_RAYS_COUNT = PROBE_TOTAL_RAYS_COUNT - PROBE_FIXED_RAYS_COUNT;
const uint PROBE_LIGHT_RAYS_COUNT = 64;
const float PROBE_LIGHT_RAYS_FRACT = float(PROBE_LIGHT_RAYS_COUNT) / float(PROBE_SHADED_RAYS_COUNT);
const uint PROBE_IRRADIANCE_RES = 6;
const uint PROBE_DISTANCE_RES = 8;
const float PROBE_RADIANCE_EXP = 5;

const float PROBE_STATE_INACTIVE = 0;
const float PROBE_STATE_ACTIVE = 1;
const float PROBE_STATE_ACTIVE_OUTDOOR = 2;

// GI
const float GI_CACHE_MULTIBOUNCE_FACTOR = 0.8f;
const float GI_LIGHT_CUTOFF = 0.0001f;

const int RAND_DIM_1D_VOL = 0;
const int RAND_DIM_1D_LIGHT_PICK = 1;

const int RAND_DIM_2D_DIFFUSE_0 = 0;
const int RAND_DIM_2D_DIFFUSE_1 = 1;
const int RAND_DIM_2D_SPECULAR_0 = 2;
const int RAND_DIM_2D_SPECULAR_1 = 3;
const int RAND_DIM_2D_SHADOW = 4;
const int RAND_DIM_2D_LIGHT_UV = 6;

// Transparency
const int OIT_LAYERS_HIGH = 4;
const int OIT_LAYERS_ULTRA = 6;
const int OIT_REFLECTION_LAYERS = 2;

const int MATERIAL_SOLID_BIT = 32768;  // 0b1000000000000000
const int MATERIAL_INDEX_BITS = 16383; // 0b0011111111111111

// Atmosphere
const int SKY_MULTISCATTER_LUT_RES = 32;
const int SKY_PRE_ATMOSPHERE_SAMPLE_COUNT = 16; // higher count due to shadow sampling
const int SKY_MAIN_ATMOSPHERE_SAMPLE_COUNT = 12;
const int SKY_CLOUDS_SAMPLE_COUNT = 96;
const float SKY_CLOUDS_HORIZON_CUTOFF = 0.005f;
const float SKY_CLOUDS_OFFSET_SCALE = 0.00007f;
// sigma_t per density unit; density reads as LWC g/m3, sigma = 0.75*LWC/r_eff_um. Mirrors Ray SKY_CLOUD_EXTINCTION
const float SKY_CLOUD_EXTINCTION = 0.1f;
// Wrenninge MS fit calibrated against Ray PT; mirrors Ray Constants.inl (dl = true optical depth)
const float SKY_CLOUD_EXP_SCALE_R = 0.8f;
const float SKY_CLOUD_EXP_SCALE_G = 0.2f;
const float SKY_CLOUD_EXP_SCALE_B = 0.02f;
const float SKY_CLOUD_GAIN_R = 2.1f;
const float SKY_CLOUD_GAIN_G = 0.84f;
const float SKY_CLOUD_GAIN_B = 0.42f;
// Gain of the air multiscatter LUT term inside the cloud march (Ray parity knob)
const float SKY_CLOUD_AMBIENT_GAIN = 1.0f;
// Mie asymmetry g: single source for the realtime analytic phase, the CPU mirror (Atmosphere.cpp)
// and the PT integrator (sky_pt_common.glsl)
const float SKY_MIE_G = 0.85f;

// Normalizes the mean linear value of the moon texture (~0.318) to the physical lunar albedo (~0.113), so that
// shading the textured disc matches the analytical MoonIrradiance() term that uses moon_albedo directly
const float SKY_MOON_TEX_SCALE = 0.356f;
const float SKY_STARS_THRESHOLD = 14.0f;
const float SKY_SUN_BLEND_VAL = 0.000005f;

// Autoexposure
const int EXPOSURE_HISTOGRAM_RES = 64;

// Spatial hashing
const uint HASH_GRID_CACHE_ENTRIES_COUNT = (1u << 20);
const uint HASH_GRID_POSITION_BIT_NUM = 9u;
const uint HASH_GRID_POSITION_BIT_MASK = (1u << HASH_GRID_POSITION_BIT_NUM) - 1;
const uint HASH_GRID_LEVEL_BIT_NUM = 4u;
const uint HASH_GRID_LEVEL_BIT_MASK = (1u << HASH_GRID_LEVEL_BIT_NUM) - 1;
const uint HASH_GRID_HASH_MAP_BUCKET_SIZE = 16u;
const uint HASH_GRID_INVALID_CACHE_ENTRY = 0xFFFFFFFFu;
const uint HASH_GRID_LEVEL_BIAS = 0u; // positive bias adds extra levels with content magnification
const uint HASH_GRID_INVALID_HASH_KEY = 0u;
const float HASH_GRID_POSITION_BIAS = 0.0001f;

// Radiance caching
const float RAD_CACHE_RADIANCE_COMPRESSION = 64.0f;
const float RAD_CACHE_GRID_LOG_BASE = 2.0f;
const uint RAD_CACHE_STALE_FRAME_COUNT_MAX = 128;
const float RAD_CACHE_GRID_SCALE = 30.0f;

#define USE_OCT_PACKED_NORMALS 1

#define FLT_EPS 0.0000001
