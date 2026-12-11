/* In-app GitHub HTTPS Releases updater for Mac9Tube (Mac OS 9).
 * Checks https://api.github.com/repos/Destiouj/mac9tube/releases/latest
 * (with automatic https://github.com/.../releases/latest redirect fallback),
 * streams the MacBinary .app.bin over HTTPS with a Platinum progress bar,
 * verifies MacBinary II CRC + APPL/M9TB type/creator, replaces the running
 * binary atomically, and relaunches via LaunchApplication. */
#ifndef MAC9TUBE_UPDATER_H
#define MAC9TUBE_UPDATER_H

#include "net/net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAC9TUBE_GITHUB_REPO "Destiouj/mac9tube"
#define RECORDILLA_GITHUB_REPO "Destiouj/recordilla"

typedef struct UpRelease {
    bool ok;
    char version[32];
    char url[512];
    uint32_t size;
    char notes[256];
} UpRelease;

/* Portable semver comparison and GitHub release JSON/redirect parsers (host-testable). */
int updater_compare_ver(const char *a, const char *b);
bool updater_parse_github_release(const char *json, size_t len, UpRelease *out);
int updater_parse_github_releases(const char *json, size_t len, UpRelease *out, int max_out);
bool updater_parse_redirect_tag(const char *final_url, UpRelease *out);
bool updater_parse_redirect_tag_for(const char *final_url, const char *repo, const char *asset_prefix, UpRelease *out);

#ifdef MAC9TUBE_MACOS9
#include <Multiverse.h>

void updater_init(AuNet *net, bool *running_flag, bool auto_check, void (*status_cb)(const char *msg));
void updater_shutdown(void);
void updater_check_now(void);
void updater_open_versions(void);
void updater_prompt_install_recordilla(void);
void updater_install_recordilla(void);
void updater_idle(void);
bool updater_busy(void);
bool updater_handle_event(EventRecord *ev);
void updater_finish_relaunch(void);
#endif

#endif
