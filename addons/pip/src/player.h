// SPDX-License-Identifier: GPL-3.0-or-later
// Plays one address at a time into the picture-in-picture layer. All functions may be called from any thread.
#pragma once

enum { PIP_IDLE, PIP_LOADING, PIP_PLAYING, PIP_PAUSED, PIP_BUFFERING, PIP_ENDED, PIP_FAILED };

struct pip_request {
    const char *url, *title;
    const char *headers;     /* "Key: value\r\n..." or NULL */
    const char *subs;        /* address of a subtitle file, or NULL */
    double start;            /* seconds */
};
struct pip_track { int id; char kind; char name[96]; int on; }; /* kind: 'a' sound, 's' subtitles */
struct pip_status {
    int state;
    unsigned play;           /* grows with every new video */
    double position, duration, buffered;
    char title[256], url[2048], problem[256], video[96], audio[96], sound[96];
    int volume, muted, corner, x, y, size, opacity, sync_ms, width, height;
    /* health */
    double av_ms, av_worst_ms; /* picture minus sound when shown, average and worst of the last seconds */
    long shown, dropped, dry;
    int subs_on, subs_size, subs_delay; /* wanted at all; percent; ms, later than the picture */
    int tracks;
    struct pip_track track[32];
};

void player_init(void);
int player_play(const struct pip_request *r);   /* returns at once; failures show in the status */
void player_stop(void);
void player_pause(int on);                      /* 1, 0, or -1 to toggle */
void player_seek(double seconds);
void player_volume(int percent);                /* 0..100 */
void player_mute(int on);                       /* 1, 0, or -1 to toggle */
/* corner 0..4 (top left, top right, bottom left, bottom right, centre; the status says 5: elsewhere), size 10..100 % of the
 * screen's width, opacity 10..100 %; -1 keeps the value */
void player_place(int corner, int size, int opacity);
/* Anywhere: 0..100 % of the free room from the left and from the top; -1 keeps the value. */
void player_move(int x, int y);
void player_sync(int ms);                       /* shows the picture this much later than the sound */
void player_track(char kind, int id);           /* id -1 with 's': no subtitles */
void player_subs(const char *url);              /* another subtitle file for the running video */
void player_subs_look(int on, int percent, int delay_ms); /* on -1 and percent -1 keep the value */
void player_status(struct pip_status *s);
const char *player_state_name(int state);
