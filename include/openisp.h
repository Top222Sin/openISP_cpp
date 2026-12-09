#ifndef OPENISP_CPP_H
#define OPENISP_CPP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct IspHandle IspHandle;
typedef enum IspStatus {
    ISP_OK = 0, ISP_INVALID_ARGUMENT = 1, ISP_CONFIG_ERROR = 2,
    ISP_OUT_OF_MEMORY = 3, ISP_PROCESS_ERROR = 4
} IspStatus;
typedef enum IspScalar {
    ISP_I32 = 1, ISP_F64 = 2, ISP_U8 = 3
} IspScalar;

// Optional per-stage observation. The span is borrowed until the callback returns.
// Layout is contiguous HWC. Do not call process or release on this handle from the callback.
typedef void (*IspTrace)(void* user, const char* stage, IspScalar scalar, const void* data,
                         int width, int height, int channels);

// Width and height are even. Pass 0 for either dimension to use the CSV value.
// The caller owns the handle after success. Error buffer is optional and always NUL-terminated.
IspStatus isp_init(IspHandle** out, const char* csv_path, int width, int height,
                   char* error, size_t error_size);

// RAW is one unpacked uint16 sample per pixel. Output is interleaved uint8 Y,U,V.
// Sizes are element counts. Input and output must not overlap. One process call per handle
// at a time; independent handles may be used concurrently.
IspStatus isp_process(IspHandle* isp, const uint16_t* raw, size_t raw_count,
                      uint8_t* yuv, size_t yuv_count, IspTrace trace, void* user,
                      char* error, size_t error_size);

// Release a handle returned by init. Passing null is allowed.
void isp_release(IspHandle* isp);

#ifdef __cplusplus
}
#endif
#endif
