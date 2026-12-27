#ifndef INVAR_WEB_AUTH_H
#define INVAR_WEB_AUTH_H

// Start on the UI thread. The callback borrows its UTF-8 strings for the call.
// A new session completes the previous one with error "cancelled".
typedef void (*mb_web_auth_done)(const char *url, const char *error, void *ctx);
void mb_host_web_auth(const char *url, const char *scheme, mb_web_auth_done done, void *ctx);
const char *mb_host_app_scheme(void);  // borrowed
char *mb_host_web_auth_take_pending(void);  // caller frees, NULL when absent

#endif
