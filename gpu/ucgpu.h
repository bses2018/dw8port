/* C interface of the GPU library (gpu/): shadPS4's Liverpool/Vulkan video core,
 * GnmDriver, VideoOut and kernel event queues, adapted to the native loader. */
#ifndef UCGPU_H
#define UCGPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
    const char *app0;           /* game folder (sce_sys artwork for the menu), or NULL */
} UcGpuConfig;
/* Registers kernel event queues (needed with or without graphics). */
void ucgpu_register_kernel(void);
/* Co-op: the game folder and param.sfo identity for the network and PSN libraries. */
void ucnet_configure(const char *app0, const char *serial, const char *title, const char *app_ver);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int ucgpu_init(const UcGpuConfig *config);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t ucgpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int ucgpu_handle_fault(void *ucontext, void *address);
/* UC_WRITE_LOG=1: prints the logged GPU-side writes to guest memory near the fault. */
void ucgpu_dump_guest_writes(void *ucontext);
/* Keyboard text entry through the game window (IME dialog). begin returns 0 when
 * no window exists; poll returns 0 typing, 1 confirmed, 2 cancelled (UTF-8 text). */
int ucgpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int ucgpu_text_input_poll(char *out_utf8, uint64_t size);
/* 1 while the in-game settings menu is open: the game's pad input is held neutral. */
int ucgpu_overlay_captures_input(void);
/* Mouse controls: look=1 captures the cursor while the game window has the focus (relative
 * mode). sample returns the motion (pixels) and wheel steps since the last call and the held
 * buttons (1 left, 2 right, 4 middle, 8 X1, 16 X2); 1 while the cursor is captured. */
void ucgpu_mouse_configure(int look);
int ucgpu_mouse_sample(float *dx, float *dy, uint32_t *buttons, int *wheel);
/* Heading (degrees, about the vertical axis) of the camera the game last rendered with and how old
 * it is; 0 before the first frame with a known camera. */
int ucgpu_camera_yaw(float *yaw_degrees, double *age_seconds);
/* dw8port extras (gpu/shim/ucport_extras.h): an achievement notice over the game (grade 'P' 'G'
 * 'S' 'B' or 0; png: the trophy's picture or NULL), dropped unless achievement_toasts=1; and a
 * startup timing line "Startup: +N ms <what>" (UC_STARTUP_TIMING=1; the first mark is time 0). */
void ucgpu_achievement_notice(const char *name_utf8, const char *detail_utf8, int grade,
                              const void *png, uint64_t png_size);
void ucgpu_startup_mark(const char *what);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned ucgpu_symbol_count(void);
#ifdef __cplusplus
}
#endif
#endif
