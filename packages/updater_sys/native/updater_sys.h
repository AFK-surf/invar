// Minimal cross-platform C11/ObjC OS primitive ABI for `invar-updater`.
// Zero shell interpolation; all paths and arguments are passed strictly as typed parameters.
//
// A name another updater built on this package sets for itself is a parameter; NULL or "" means the `invar-updater`
// default (the UP_DEFAULT_* below). `env_prefix` and `mutex_prefix` are 1..64 ASCII letters, digits and '_'
// (`mutex_prefix`: also '-' and '.'), `env_prefix` not starting with a digit. A call given any other fails.
#ifndef INVAR_UPDATER_SYS_H
#define INVAR_UPDATER_SYS_H

#include <stdint.h>

#define UP_DEFAULT_ENV_PREFIX "INVAR_UPDATER"
#define UP_DEFAULT_MUTEX_PREFIX "invar-updater"
#define UP_DEFAULT_USER_AGENT "invar-updater/1"

#ifdef __cplusplus
extern "C" {
#endif

// The prefix to use: the default for NULL or "", `prefix` when well-formed, else NULL.
const char *up_env_prefix_or_default(const char *prefix);
const char *up_mutex_prefix_or_default(const char *prefix);

// ---- Process & runtime basics ----

int64_t up_pid(void);
int64_t up_ppid(void);
int64_t up_wall_unix(void);
int64_t up_mono_ms(void);
void up_sleep_ms(int64_t ms);
void up_exit(int32_t code);
int32_t up_write_stdout(const char *data, int64_t len);
int32_t up_write_stderr(const char *data, int64_t len);
char *up_args(int64_t *out_len);
char *up_getenv(const char *name, int64_t *out_len);
int32_t up_setenv(const char *name, const char *val);
char *up_os_name(int64_t *out_len);
char *up_os_version(int64_t *out_len);
char *up_random_hex(int32_t nbytes, int64_t *out_len);
void up_free(void *ptr);

// ---- Exclusive cross-process lock (POSIX flock / Windows Named Mutex) ----

// Returns handle > 0 on lock acquired, 0 if busy (held by another process), < 0 on I/O error.
// Programs that exclude each other must pass the same `mutex_prefix`: on Windows it is part of the mutex's name
// (`Local\<mutex_prefix>-<hash of lock_path>`). POSIX locks the file itself and only checks the prefix.
int64_t up_lock_try(const char *lock_path, const char *mutex_prefix);
int32_t up_lock_release(int64_t handle);

// ---- Durable filesystem primitives ----

// Returns 1 if path exists (without following final symlink if symlink_ok != 0), 0 otherwise.
int32_t up_exists(const char *path);
int32_t up_is_dir(const char *path);
// Kind of `path` itself, never following a final symlink / reparse point:
// 0 missing, 1 regular file, 2 directory, 3 symlink or reparse point, 4 anything else.
int32_t up_path_kind(const char *path);
int32_t up_is_exec(const char *path);
int32_t up_set_exec(const char *path);
int32_t up_is_writable_dir(const char *dir_path);
int64_t up_file_size(const char *path);
int32_t up_mkdir_p(const char *path);
int32_t up_rm_rf(const char *path);
int32_t up_rename(const char *src, const char *dst);
int32_t up_rename_retry(const char *src, const char *dst, int64_t timeout_ms);
int32_t up_link_or_copy(const char *src, const char *dst);

// Return 1 if `exe_path` is currently executing/mapped by a live process, 0 if free/absent, -1 on error.
// POSIX: also 1 for the path in `<env_prefix>_TEST_IN_USE_PATH` (tests).
int32_t up_exe_in_use(const char *exe_path, const char *env_prefix);

// Read entire file into heap buffer (caller frees via up_free). Returns NULL on error.
char *up_read_file(const char *path, int64_t *out_len);

// Read up to `max_bytes` from the start of `path`, or up to `len` bytes starting at `offset`.
// Returns a heap buffer (caller frees via up_free) with actual byte count in `*out_len`.
// An `offset` past EOF returns an empty non-NULL buffer (`*out_len == 0`).
// Returns NULL on invalid arguments, open failure, or I/O error.
char *up_read_file_prefix(const char *path, int64_t max_bytes, int64_t *out_len);
char *up_read_file_range(const char *path, int64_t offset, int64_t len, int64_t *out_len);

// Streaming file writer handle (returns handle > 0 on success, -1 on failure).
int64_t up_file_write_open(const char *path, int32_t exec_mode);
int32_t up_file_write_chunk(int64_t handle, const char *data, int64_t len);
int32_t up_file_write_close(int64_t handle);

// Create a symbolic link at `link_path` pointing to `target`.
// Returns 0 on success, -1 on failure (always -1 on Windows).
int32_t up_symlink(const char *target, const char *link_path);

// Write data durably via sibling tmp file + fsync/FlushFileBuffers + atomic rename + dir fsync.
// A target open elsewhere is replaced all the same, its readers going on with the old one; on Windows only where they
// share it for deleting: `retry_ms` > 0 has the rename retried that long while one (a scanner) does not. 0: tried once.
// Returns 0 on success, negative errno/error code on failure.
int32_t up_write_file_atomic(const char *path, const char *data, int64_t len, int64_t retry_ms);

// Streaming FIPS 180-4 SHA-256 of a file (64-char lowercase hex, caller frees via up_free).
char *up_file_sha256(const char *path, int64_t *out_len);

// List immediate subdirectory names matching decimal build numbers (NUL-separated).
char *up_list_dir(const char *dir_path, int64_t *out_len);

// List all direct child entry names under `dir_path` except "." and ".." (NUL-separated, caller frees via up_free).
char *up_list_entries(const char *dir_path, int64_t *out_len);

// Persistent rotating updater log (max ~1 MiB, rotates to .1).
int32_t up_log_append(const char *log_path, const char *line, int64_t len);

// ---- Process management ----

// Returns 1 if pid is alive, 0 if gone, -1 on permission/error.
int32_t up_pid_alive(int64_t pid);

// Resolve the executable image path for `pid` (> 0). Caller frees via up_free.
// Returns NULL on failure or when `pid <= 0`.
// On Linux, a trailing " (deleted)" suffix from /proc/<pid>/exe is stripped.
// On macOS, proc_pidpath may return NULL once the executable image has been unlinked.
char *up_pid_exe_path(int64_t pid, int64_t *out_len);

// Send SIGUSR2 to `pid` (> 0). Returns 0 on success, -1 on failure (always -1 on Windows or when `pid <= 0`).
int32_t up_signal_usr2(int64_t pid);

// Write `len` bytes to a Windows named pipe (`\\.\pipe\...`), waiting up to `timeout_ms` if busy.
// Returns 0 on success, -1 on failure with a diagnostic message in `err_buf` (always -1 off Windows).
int32_t up_win_named_pipe_write(
    const char *pipe_name,
    const char *data,
    int64_t len,
    int64_t timeout_ms,
    char *err_buf,
    int64_t err_cap);

// Waits up to timeout_ms for pid to exit. Returns 1 if exited, 0 if timed out.
int32_t up_wait_pid_gone(int64_t pid, int64_t timeout_ms);

// Gracefully terminate pid (SIGTERM + grace_ms + SIGKILL on POSIX; TerminateProcess on Windows), waiting until exited.
// Returns 1 if pid is confirmed gone, 0 otherwise.
int32_t up_terminate_pid(int64_t pid, int64_t grace_ms);

// Spawn a child process (no shell). argv_nul is NUL-separated arguments (including argv[0]).
// Returns child pid > 0 on success, <= 0 on error (err_buf populated).
int64_t up_spawn_detached(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    const char *cwd,
    char *err_buf,
    int64_t err_cap);

// Spawn a child process and wait up to timeout_ms (or forever if timeout_ms < 0).
// Writes exit code to *out_exit_code (-1 if killed/timed out). Returns 0 on clean wait, 1 on timeout, < 0 on spawn err.
int32_t up_spawn_wait(
    const char *program,
    const char *argv_nul,
    int64_t argv_len,
    const char *cwd,
    int64_t timeout_ms,
    int32_t *out_exit_code,
    char *err_buf,
    int64_t err_cap);

// ---- OS-native resumable HTTPS Range download ----

// Downloads url to dest_path (resuming dest_path.part if present, checking expected_size > 0 if given).
// `user_agent` is sent on Windows; macOS sends CFNetwork's own and Linux the one of the tool it runs.
// Returns 0 on success, < 0 on failure (err_buf populated).
int32_t up_http_download(
    const char *url,
    const char *dest_path,
    int64_t expected_size,
    const char *user_agent,
    char *err_buf,
    int64_t err_cap);

// ---- macOS-specific atomic bundle & code-signing primitives (safe stubs on non-macOS) ----

// Returns 1 if path_a and path_b (or their existing parent dirs) reside on the same filesystem volume.
int32_t up_same_volume(const char *path_a, const char *path_b);

// Single-syscall atomic exchange of two paths on the same volume (macOS APFS renameatx_np RENAME_SWAP).
// Returns 0 on success, negative errno on failure (e.g. -EXDEV if cross-volume).
int32_t up_atomic_swap(const char *path_a, const char *path_b, char *err_buf, int64_t err_cap);

// Recursively remove com.apple.quarantine xattr on macOS (no-op returning 0 elsewhere). 0 only where every file was seen
// without the mark afterwards; else the first failure (-errno). macOS asks the person before it opens a marked app and
// tells the caller nothing, so an app this fails for must not be put in place.
int32_t up_strip_quarantine(const char *path);

// Resolve macOS AppTranslocation original path (returns copy of input path if not translocated / non-macOS).
char *up_resolve_translocated(const char *bundle_path, int64_t *out_len);

// Pre-swap macOS .app bundle verification:
// Checks Info.plist CFBundleIdentifier (matches target_app if non-empty), CFBundleVersion == expected_build
// (if > 0) and > prev_build, LSMinimumSystemVersion <= current macOS, CFBundleExecutable exists and is X_OK,
// and when require_signed != 0 runs SecStaticCodeCheckValidity (AllArchitectures | NestedCode | StrictValidate)
// against target_app's Designated Requirement (or self if target_app is empty).
// Returns 0 if valid, < 0 on failure with human-readable reason in err_buf.
int32_t up_mac_verify_bundle(
    const char *staged_app,
    const char *target_app,
    int64_t expected_build,
    int64_t prev_build,
    int32_t require_signed,
    char *err_buf,
    int64_t err_cap);

// Open a macOS .app bundle via NSWorkspace with explicit trial environment variables
// (<env_prefix>_NONCE, <env_prefix>_BUILD, <env_prefix>_STATE_DIR), as the app's one run
// (createsNewApplicationInstance = NO: an instance already running in `app_path` is activated and
// its PID returned, without the environment; another copy of the same app elsewhere is not one).
// A process of the app that ended is first waited for to leave LaunchServices' list (up to 2 s), and a failure is told
// to the caller alone, never to the person in a dialog.
// Returns:
//   > 0 : launched process PID (checked in cleanly)
//     0 : launch issued, completion callback still pending past timeout_ms (caller should keep
//         waiting for health receipt by nonce and call up_mac_terminate_bundle on rollback)
//   < 0 : the app does not run (err_buf holds the domain and code of each error, or that there was none).
//         LaunchServices answers this alike for a process the system would not let run and for one that
//         crashed as it started, so `out_end` tells them apart: the wait status of the process seen to
//         start from `app_path` and end meanwhile, -1 where none was seen.
int64_t up_mac_open_app(
    const char *app_path,
    const char *nonce,
    int64_t build,
    const char *state_dir,
    const char *env_prefix,
    int64_t timeout_ms,
    int64_t *out_end,
    char *err_buf,
    int64_t err_cap);

// Terminate any running macOS process belonging to `app_path` (both checked-in NSRunningApplication
// instances matching bundleURL/bundleId and pre-check-in processes whose executable resides inside
// `app_path/`). Returns >= 0 (number terminated) when enumeration succeeded without truncation and
// every matched process is confirmed dead; returns -1 on enumeration/allocation failure or if any
// matched process failed to exit (returns 0 on non-macOS).
int32_t up_mac_terminate_bundle(const char *app_path, int64_t grace_ms);

// Returns 1 if `pid` is alive and (on macOS) its executable path lies inside `app_path/`
// or its NSRunningApplication bundleURL matches `app_path`; returns 0 otherwise.
// On non-macOS returns up_pid_alive(pid).
int32_t up_mac_pid_in_bundle(int64_t pid, const char *app_path);

// Read integer CFBundleVersion from a macOS .app bundle's Contents/Info.plist (returns > 0 on success, -1 otherwise).
int64_t up_mac_bundle_build(const char *app_path);

// Count running processes (excluding self) whose executable path lies inside `app_path/` on macOS.
// Returns >= 0 on complete enumeration, -1 on enumeration/allocation failure (0 on non-macOS).
int32_t up_mac_bundle_running_count(const char *app_path);

// Drop LaunchServices' record of the bundle at `path` (`lsregister -u`), so a copy the updater kept beside the app
// (a staged build, the build it replaced) is never offered as an app of its own. Returns 1 when lsregister ran and
// exited 0, 0 otherwise (always 0 on non-macOS).
int32_t up_mac_ls_unregister(const char *path);

// Advance `path`'s mtime strictly past its current value and re-register it with LaunchServices
// (`LSRegisterURL(..., true)`) when `path` is a real `.app` bundle directory containing `Contents/Info.plist`.
// Prevents macOS LaunchServices from keeping a stale AppRecord / Launch Constraint after an in-place swap or
// restore of archives with identical timestamps. Returns 1 when refreshed, 0 otherwise (always 0 on non-macOS).
int32_t up_mac_refresh_bundle(const char *path);

// Whether process `pid` runs an image inside the bundle at `app_path`: the kernel's path of its executable only
// (`proc_pidpath`, which follows the file a swap moved elsewhere), never the bundle URL LaunchServices recorded when it
// started. 1 if so, 0 otherwise (always 0 on non-macOS).
int32_t up_mac_pid_image_in_bundle(int64_t pid, const char *app_path);

// Whether the macOS app bundle at `app_path` bundles a configured updater helper (`InvarUpdaterHelper` in
// Contents/Info.plist, defaulting to the host's default helper path, strictly inside `app_path`) whose `--version`
// advertises `caps:non-app-bundles`, meaning it can identify and recover non-`.app` staged/backup bundle paths
// (`next.bundle` / `prev.bundle`). 1 if so, 0 otherwise.
int32_t up_mac_bundle_supports_non_app_names(const char *app_path);

#ifdef __cplusplus
}
#endif

#endif // INVAR_UPDATER_SYS_H
