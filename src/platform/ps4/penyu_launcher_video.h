#ifndef PENYU_LAUNCHER_VIDEO_H
#define PENYU_LAUNCHER_VIDEO_H

#include "port_base/penyu_host.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PenyuLauncherVideo PenyuLauncherVideo;

typedef struct {
    void (*set_volume)(void *context, int percent);
    void (*request_quit)(void *context);
    void *context;
    const char *settings_path;
} PenyuLauncherMenuCallbacks;

PenyuLauncherVideo *penyu_launcher_video_open(PenyuHost *host);
void penyu_launcher_video_set_menu_callbacks(PenyuLauncherVideo *video,
                                             const PenyuLauncherMenuCallbacks *callbacks);
/* Draw a launcher status/progress screen (percent < 0 hides the progress bar). */
void penyu_launcher_video_show_status(PenyuLauncherVideo *video,
                                      const char *title,
                                      const char *line1,
                                      const char *line2,
                                      const char *line3,
                                      int percent);
/* Show an interactive error/setup screen; returns 1 for Cross (retry) or 0 for Circle (exit). */
int penyu_launcher_video_wait_prompt(PenyuLauncherVideo *video,
                                     const char *title,
                                     const char *line1,
                                     const char *line2,
                                     const char *line3,
                                     const char *footer);
/* Non-blocking check whether Circle (cancel/skip) is currently held on DualShock 4. */
bool penyu_launcher_video_cancel_pressed(PenyuLauncherVideo *video);
void penyu_launcher_video_close(PenyuLauncherVideo *video);

#ifdef __cplusplus
}
#endif

#endif
