#ifndef UC_RUNTIME_H
#define UC_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in uc_longjmp
 * (gpu/shim/ucport_toggles.h uses the same buffer type). */
typedef uc_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) uc_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
#define ABI __attribute__((sysv_abi))
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
uintptr_t runtime_eventflag_resolve(const char *name);
void runtime_eventflag_report(void);
/* Job-queue rescue (runtime_jobqueue.c). set_if_waited sets bits only when a thread is queued on
 * the flag, none of the bits is set and *nonzero (when given) is not 0, all under the flag lock:
 * 1 set and released, 0 nobody waits, 2 already set, 3 *nonzero is 0, -1 not a live flag. */
int runtime_eventflag_set_if_waited(void *handle, uint64_t bits, const uint32_t *nonzero);
const char *runtime_eventflag_name(void *handle);
/* Hang watch (runtime_hangwatch.c, UC_HANG_WATCH=1): wrap counts the game's flips (the function an
 * import resolved to, or its counting stand-in); start runs the watch thread. */
void runtime_eventflag_dump(FILE *out);
uintptr_t runtime_hangwatch_wrap(const char *name, uintptr_t address);
void runtime_hangwatch_start(void);
int runtime_thread_finished(void *handle);
uintptr_t runtime_jobqueue_yield_hook(void);
void *runtime_image_base(void);
uint64_t runtime_image_size(void);
uintptr_t runtime_ult_resolve(const char *name);
uintptr_t runtime_ngs2_resolve(const char *name);
uintptr_t runtime_offline_resolve(const char *name);
uintptr_t runtime_audiodec_resolve(const char *name);
void runtime_audiodec_report(void);
void runtime_ngs2_report(void);
/* Guest-capable host threads (runtime_thread.c); 0 or a positive errno value. */
int32_t runtime_thread_spawn(void **out, void *(ABI *entry)(void *), void *argument, uint64_t stack, const char *name);
int32_t runtime_thread_join_spawned(void *thread, void **result);
void runtime_ult_report(void);
unsigned runtime_sema_waiters(uint32_t id);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
/* Whether a scoped import ("NID#lib#module") names the given NID, whatever its suffix. */
int runtime_same_nid(const char *scoped, const char *nid);
uintptr_t runtime_fiber_resolve(const char *name);
void runtime_fiber_report(void);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
void runtime_thread_attach_host(const char *name);
/* Host functions the loader runs at the start of matching guest functions (probe.c): the code
 * at `offset` must equal `signature`; `moved` bytes of whole position-independent instructions
 * move to the thunk. The callback gets the guest's rdi, rsi and r14 there and the image base.
 * Without a callback, `patch` replaces the first `moved` bytes instead (a fix in the game's code). */
typedef struct {
    const char *name;
    uint64_t offset;
    const unsigned char *signature;
    size_t signature_size, moved;
    void (__attribute__((ms_abi)) *callback)(uint64_t rdi, uint64_t rsi, uint64_t image, uint64_t r14);
    const unsigned char *patch;
} RuntimeGuestCallback;
const RuntimeGuestCallback *runtime_guest_callbacks(size_t *count);
#endif
