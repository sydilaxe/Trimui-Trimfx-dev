/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BRICKIO_APPUPDATE_H
#define BRICKIO_APPUPDATE_H
/* An app's own update from its GitHub releases (https.c): is there a newer one, and if the player says so, its package
 * unpacked over the app's folder. The settings, songs and recordings stay, as the app says which files those are.
 *
 *   static int mine(const char *rel, int exists) { return !strcmp(rel, "state.txt") || !strncmp(rel, "rec/", 4); }
 *   static const UpdateApp app = {.repo = "owner/name", .version = APP_VERSION, .asset = "App-mustardos.muxapp",
 *                                 .folder = "App/", .binary = "app", .api_env = "APP_UPDATE_API", .mine = mine};
 *   update_setup(&app); https_init("App/" APP_VERSION " (TrimUI Brick)", "cacert.pem"); update_check_start();
 *
 * then, once a frame, update_status()->state. A failed update leaves the version that was there. */
#include <stddef.h>

typedef struct {
    const char *repo, *version;
    const char *asset;   /* the release's file for this build of the app */
    const char *folder;  /* where its zip holds the app, "App/" */
    const char *binary;  /* the program: a package without it is refused */
    const char *api_env; /* the environment variable that points the check at a local server (tools/app/fake_github.py) */
    /* the player's files, which an update never writes. rel: in the app's folder; exists: there is one already */
    int (*mine)(const char *rel, int exists);
} UpdateApp;

/* the exit status that has launch.sh start the app again (the new version) */
#define RELAUNCH_STATUS 75

enum {
    UP_IDLE,         /* not checked yet */
    UP_CHECKING,
    UP_CURRENT,      /* this is the latest release */
    UP_AVAILABLE,    /* there is a newer one: latest, url */
    UP_CHECK_FAILED, /* err */
    UP_INSTALLING,   /* progress 0..100 */
    UP_INSTALLED,    /* the new files are in place: start again */
    UP_FAILED        /* err: the version that was there still is */
};

typedef struct UpdateStatus {
    volatile int state, progress;
    char latest[32]; /* "0.3.1" */
    char url[1024];
    char err[200];
} UpdateStatus;

void update_setup(const UpdateApp *app); /* first; app must last */
UpdateStatus *update_status(void);
const char *update_asset(void);
void update_check_start(void);                 /* on a thread: CHECKING -> CURRENT / AVAILABLE / CHECK_FAILED */
void update_install_start(const char *app_dir); /* on a thread, from AVAILABLE or FAILED: INSTALLING -> INSTALLED / FAILED */

/* the same, waited for: 0, or -1 */
int update_check(void);
int update_install(const char *app_dir);
/* a command that checks and installs into a folder, for the tests: its main's return value */
int update_main(int argc, char **argv);

/* the version a ("v0.3.1" or "0.3.1") is newer than b */
int version_newer(const char *a, const char *b);
/* a package unpacked over dir: 0, or -1 with err */
int update_unzip(const unsigned char *zip, long len, const char *dir, char *err, size_t errlen);

#endif
