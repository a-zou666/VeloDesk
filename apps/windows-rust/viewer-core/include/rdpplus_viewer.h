#ifndef RDPPLUS_VIEWER_H
#define RDPPLUS_VIEWER_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Implemented ABI version 3 (Windows x64, cdecl).
 * ABI structs start with struct_size; pointers never transfer implicit ownership.
 * UTF-8 strings are pointer+length, not NUL-terminated; secrets must not be logged.
 * No C++ type, exception, libwebrtc object, or Rust object crosses this boundary. */
typedef struct rpv_session rpv_session;
typedef struct rpv_frame rpv_frame;
typedef struct { const uint8_t* data; size_t size; } rpv_bytes;
typedef enum { RPV_OK=0, RPV_INVALID_ARGUMENT=1, RPV_INVALID_STATE=2,
    RPV_SIGNAL_FAILED=3, RPV_MEDIA_FAILED=4, RPV_UNSUPPORTED=5 } rpv_result;
typedef enum { RPV_CONNECTING=0, RPV_CONNECTED=1, RPV_RECOVERING=2,
    RPV_FAILED=3, RPV_CLOSED=4 } rpv_state;
typedef enum { RPV_RGBA8=0, RPV_NV12=1, RPV_I420=2 } rpv_pixel_format;
typedef enum { RPV_CPU_PLANES=0, RPV_D3D11_SHARED_HANDLE=1 } rpv_frame_storage;
typedef struct {
    uint32_t struct_size;
    uint64_t request_id;
    /* JSON actions offer/answer/resume-connect. The existing
     * Go bridge owns SdpAuth sealing/opening and pinned HTTPS; do not seal twice. */
    rpv_bytes action_json;
} rpv_signal_request;
typedef struct {
    uint32_t struct_size;
    uint32_t width, height;
    int64_t timestamp_us;
    rpv_pixel_format format;
    rpv_frame_storage storage;
    /* Borrowed planes valid while frame is retained. D3D11 handle belongs to
     * frame. Do not CloseHandle; frame_release owns its lifetime. */
    const uint8_t* planes[3];
    uint32_t strides[3];
    uintptr_t shared_handle;
    uint64_t acquire_key, release_key;
} rpv_frame_info;
typedef struct {
    uint32_t struct_size;
    uint64_t frames_received, frames_decoded, frames_presented, frames_dropped;
    double rtt_ms, fps, mbps, jitter_buffer_ms, decode_ms, input_rtt_ms;
    uint64_t packets_lost, packets_received, input_applied_sequence;
    uint32_t width, height;
    uint8_t relayed, view_only, hardware_decoder;
    /* Labels/path and interval summaries mirror Android ConnectionDiagnostics.
     * Text is UTF-8, excludes credentials, SDP, IPs and typed input. */
    rpv_bytes path, diagnostics;
    uint64_t total_bytes;
    double loss_percent;
    uint64_t transport_dropped;
    uint8_t idle;
    uint32_t idle_epoch;
    uint64_t generation, idle_revision;
} rpv_stats;
typedef struct {
    uint32_t struct_size;
    void* user;
    void (*on_state)(void*, rpv_state, rpv_bytes error);
    void (*on_signal_request)(void*, const rpv_signal_request*);
    /* Serialized in decoder order within a generation, including the handoff
     * to direct delivery. Retain the borrowed reference before queueing it. */
    void (*on_frame)(void*, rpv_frame*);
    void (*on_wire_message)(void*, rpv_bytes);
    void (*on_clipboard)(void*, rpv_bytes utf8);
    void (*on_stats)(void*, const rpv_stats*);
    /* Optional paired allocator. The lease owns contiguous writable RGBA8
     * until release_pixels; after publication its bytes are immutable. */
    void* (*acquire_pixels)(void*, uint32_t, uint32_t, uint8_t**);
    void (*release_pixels)(void*);
    /* Before a new peer starts, or with the unchanged generation and tier
     * when replacement admission fails. Both byte spans are borrowed. */
    void (*on_stream)(void*, uint64_t generation, rpv_bytes quality, rpv_bytes error);
} rpv_callbacks;
typedef struct {
    uint32_t struct_size;
    uint32_t abi_version;
    /* viewer-info JSON: handle, iceServers, relay. Copied during create(). */
    rpv_bytes viewer_info_json;
    rpv_bytes quality;
    uint8_t clipboard_enabled, audio_enabled, view_only;
    rpv_callbacks callbacks;
} rpv_config;

uint32_t rpv_abi_version(void);
rpv_result rpv_create(const rpv_config*, rpv_session** out);
rpv_result rpv_start(rpv_session*);
/* These functions enqueue work on the owning signaling thread, never run
 * libwebrtc calls on the Slint UI thread. Payloads are copied before return. */
rpv_result rpv_signal_reply(rpv_session*, uint64_t request_id,
    uint32_t http_status, rpv_bytes response_json);
rpv_result rpv_send_wire(rpv_session*, rpv_bytes encoded_message);
rpv_result rpv_send_text(rpv_session*, rpv_bytes utf8);
rpv_result rpv_set_clipboard(rpv_session*, uint8_t enabled, rpv_bytes utf8);
rpv_result rpv_set_audio(rpv_session*, uint8_t enabled);
rpv_result rpv_set_quality(rpv_session*, rpv_bytes quality);
rpv_result rpv_reconnect(rpv_session*);
rpv_result rpv_presented(rpv_session*);
rpv_result rpv_presented_peer(rpv_session*, uint32_t peer);
uint32_t rpv_frame_peer(const rpv_frame*);
uint64_t rpv_frame_generation(const rpv_frame*);
const void* rpv_frame_pixels(const rpv_frame*);
rpv_result rpv_release_held_input(rpv_session*);
rpv_result rpv_close(rpv_session*);
/* destroy waits for all callbacks/work to drain; forbidden inside a callback.
 * Rust calls destroy on its background owner thread, not on the UI thread. */
void rpv_destroy(rpv_session*);
void rpv_frame_retain(rpv_frame*);
void rpv_frame_release(rpv_frame*);
rpv_result rpv_frame_describe(const rpv_frame*, rpv_frame_info* out);

#ifdef __cplusplus
}
#endif
#endif
