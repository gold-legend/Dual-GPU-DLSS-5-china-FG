#pragma once
// Reconstructed native-input ABI v1 header (the original third_party copy was
// not shipped in the source tarball). Field layout mirrors the reader's usage
// in native_input.cpp / native_pixels.cpp / native_gpu1.cpp; this module is the
// experimental RE2 reader and is inert on titles without REFramework's
// dinput8.dll provider.

#include <cstdint>
#include <d3d12.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGPU_NATIVE_INPUT_MAGIC        0x4D475055u  // 'MGUP'
#define MGPU_NATIVE_INPUT_ABI          1u
#define MGPU_NATIVE_INPUT_SAMPLE_COUNT 16u
#define MGPU_NATIVE_INPUT_MAX_DIM      16384u

// mgpu_native_input_v1::flags bits
#define MGPU_NI_F_DX12             (1u << 0)
#define MGPU_NI_F_CAMERA           (1u << 1)
#define MGPU_NI_F_CAMERA_HISTORY   (1u << 2)
#define MGPU_NI_F_MOTION_VECTORS   (1u << 3)
#define MGPU_NI_F_DEPTH            (1u << 4)
#define MGPU_NI_F_GAMEPLAY_KNOWN   (1u << 5)
#define MGPU_NI_F_GAMEPLAY         (1u << 6)
#define MGPU_NI_F_MATCHED_FRAME    (1u << 7)
#define MGPU_NI_F_ENGINE_COPY_DONE (1u << 8)
#define MGPU_NI_F_RESOURCE_BOUNDS  (1u << 9)
#define MGPU_NI_F_TRACKED_COPY     (1u << 10)
#define MGPU_NI_F_CROSS_ADAPTER    (1u << 11)
#define MGPU_NI_F_COLOR_MATCHED    (1u << 12)
#define MGPU_NI_F_HISTORY_RESET    (1u << 13)
#define MGPU_NI_F_REVERSE_Z        (1u << 14)
#define MGPU_NI_F_GPU_VERIFIED     (1u << 15)
#define MGPU_NI_F_PIXEL_HISTORY    (1u << 16)

// mgpu_native_input_sample_v1::flags bits
#define MGPU_NI_SAMPLE_DEPTH_F32     (1u << 0)
#define MGPU_NI_SAMPLE_DEPTH_U24     (1u << 1)
#define MGPU_NI_SAMPLE_DEPTH_U16     (1u << 2)
#define MGPU_NI_SAMPLE_MV_HALF       (1u << 3)
#define MGPU_NI_SAMPLE_TRACKED_STATES (1u << 4)

// Cross-adapter transfer descriptor for the exact neural-color frame.
struct mgpu_native_input_transfer_v1
{
    uint64_t heap_handle;
    uint64_t fence_handle;
    uint64_t heap_bytes;
    uint64_t slot_bytes;
    uint32_t depth_copy_format;
    uint32_t mv_copy_format;
    uint64_t mv_offset;
    uint64_t depth_offset;
    uint32_t mv_row_pitch;
    uint32_t depth_row_pitch;
    uint64_t fence_value;
};

struct mgpu_native_input_v1
{
    uint32_t struct_size;
    uint32_t abi_version;
    uint64_t generation;
    uint64_t game_frame;
    uint64_t frame_id;
    uint64_t game_luid;
    uint32_t process_id;
    uint32_t flags;
    DXGI_FORMAT mv_format;
    DXGI_FORMAT depth_format;
    uint32_t mv_width;
    uint32_t mv_height;
    uint32_t color_width;
    uint32_t color_height;
    uint32_t depth_width;
    uint32_t depth_height;
    float view_to_clip[16];
    float clip_to_view[16];
    float clip_to_prev_clip[16];
    float prev_clip_to_clip[16];
    float camera_position[3];
    float camera_right[3];
    float camera_up[3];
    float camera_forward[3];
    float camera_near;
    float camera_far;
    float camera_fov_y;
    float camera_aspect;
    uint64_t qpc;
    uint64_t previous_game_frame;
    float mv_scale_x;
    float mv_scale_y;
    uint64_t cookie;
    mgpu_native_input_transfer_v1 transfer;
};

struct mgpu_native_input_sample_v1
{
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t count;
    uint32_t flags;
    uint64_t frame_id;
    uint64_t generation;
    uint32_t x[MGPU_NATIVE_INPUT_SAMPLE_COUNT];
    uint32_t y[MGPU_NATIVE_INPUT_SAMPLE_COUNT];
    uint32_t depth_raw[MGPU_NATIVE_INPUT_SAMPLE_COUNT];
    uint16_t mv_raw[MGPU_NATIVE_INPUT_SAMPLE_COUNT * 2u];
};

struct mgpu_native_input_api_v1
{
    uint32_t magic;
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t slot_count;
    uint32_t (*acquire_v1)(uint64_t minimum_frame, mgpu_native_input_v1 *out, uint32_t size);
    void (*release_v1)(mgpu_native_input_v1 *data);
    uint64_t (*generation_v1)(void);
    const char *(*last_reason_v1)(void);
    uint32_t (*sample_v1)(const mgpu_native_input_v1 *data, mgpu_native_input_sample_v1 *out, uint32_t size);
    uint32_t (*acquire_for_color_v1)(uint64_t game_frame, mgpu_native_input_v1 *out, uint32_t size);
    void (*bind_color_v1)(uint64_t game_frame, uint64_t previous_game_frame, uint64_t seal_qpc);
};

typedef const mgpu_native_input_api_v1 *(*mgpu_get_native_input_v1_fn)(void);

static inline bool mgpu_native_input_finite_matrix(const float *m)
{
    for (unsigned i = 0; i < 16; ++i)
        if (!(m[i] >= -1.0e30f && m[i] <= 1.0e30f))
            return false;
    return true;
}

static inline bool mgpu_native_input_bounds_valid(const mgpu_native_input_v1 *s)
{
    if (s == nullptr)
        return false;
    if (s->struct_size != sizeof(mgpu_native_input_v1) || s->abi_version != MGPU_NATIVE_INPUT_ABI)
        return false;
    if (s->game_frame == 0 || s->frame_id == 0)
        return false;
    if (s->mv_width == 0 || s->mv_height == 0 ||
        s->mv_width > MGPU_NATIVE_INPUT_MAX_DIM || s->mv_height > MGPU_NATIVE_INPUT_MAX_DIM)
        return false;
    return true;
}

static inline uint32_t mgpu_native_input_missing(uint32_t flags, int)
{
    const uint32_t needed = MGPU_NI_F_DX12 | MGPU_NI_F_CAMERA | MGPU_NI_F_CAMERA_HISTORY |
        MGPU_NI_F_MOTION_VECTORS | MGPU_NI_F_DEPTH | MGPU_NI_F_GAMEPLAY_KNOWN |
        MGPU_NI_F_GAMEPLAY | MGPU_NI_F_MATCHED_FRAME | MGPU_NI_F_ENGINE_COPY_DONE |
        MGPU_NI_F_RESOURCE_BOUNDS | MGPU_NI_F_TRACKED_COPY | MGPU_NI_F_CROSS_ADAPTER | MGPU_NI_F_COLOR_MATCHED;
    return needed & ~flags;
}

static inline bool mgpu_native_input_transfer_valid(const mgpu_native_input_v1 *s)
{
    if (s == nullptr)
        return false;
    return s->transfer.heap_handle != 0u || s->transfer.heap_bytes != 0u;
}

#ifdef __cplusplus
}
#endif
