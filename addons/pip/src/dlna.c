// SPDX-License-Identifier: GPL-3.0-or-later
// DLNA / UPnP MediaRenderer, so that apps with "play on TV" find the console: discovery (SSDP),
// description, control (SOAP) and events.
#include "web.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "pip.h"
#include "player.h"

#define GROUP "239.255.255.250"
#define U "urn:schemas-upnp-org:"
static const char *const TYPES[] = {"upnp:rootdevice", "", U "device:MediaRenderer:1", U "service:AVTransport:1", U "service:RenderingControl:1", U "service:ConnectionManager:1"};
static char uuid[64];

/* ---- description ---- */

static const char SCPD_HEAD[] = "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion><actionList>";

/* "Action in,in>out,out" with each name's state variable after a colon */
static const char *const AVT[] = {
    "SetAVTransportURI InstanceID:A_ARG_TYPE_InstanceID CurrentURI:AVTransportURI CurrentURIMetaData:AVTransportURIMetaData >",
    "SetNextAVTransportURI InstanceID:A_ARG_TYPE_InstanceID NextURI:AVTransportURI NextURIMetaData:AVTransportURIMetaData >",
    "GetMediaInfo InstanceID:A_ARG_TYPE_InstanceID > NrTracks:NumberOfTracks MediaDuration:CurrentMediaDuration CurrentURI:AVTransportURI CurrentURIMetaData:AVTransportURIMetaData NextURI:AVTransportURI NextURIMetaData:AVTransportURIMetaData PlayMedium:PlaybackStorageMedium RecordMedium:PlaybackStorageMedium WriteStatus:PlaybackStorageMedium",
    "GetTransportInfo InstanceID:A_ARG_TYPE_InstanceID > CurrentTransportState:TransportState CurrentTransportStatus:TransportStatus CurrentSpeed:TransportPlaySpeed",
    "GetPositionInfo InstanceID:A_ARG_TYPE_InstanceID > Track:CurrentTrack TrackDuration:CurrentTrackDuration TrackMetaData:CurrentTrackMetaData TrackURI:CurrentTrackURI RelTime:RelativeTimePosition AbsTime:AbsoluteTimePosition RelCount:RelativeCounterPosition AbsCount:AbsoluteCounterPosition",
    "GetDeviceCapabilities InstanceID:A_ARG_TYPE_InstanceID > PlayMedia:PlaybackStorageMedium RecMedia:PlaybackStorageMedium RecQualityModes:PlaybackStorageMedium",
    "GetTransportSettings InstanceID:A_ARG_TYPE_InstanceID > PlayMode:CurrentPlayMode RecQualityMode:PlaybackStorageMedium",
    "GetCurrentTransportActions InstanceID:A_ARG_TYPE_InstanceID > Actions:CurrentTransportActions",
    "Stop InstanceID:A_ARG_TYPE_InstanceID >", "Pause InstanceID:A_ARG_TYPE_InstanceID >",
    "Play InstanceID:A_ARG_TYPE_InstanceID Speed:TransportPlaySpeed >",
    "Seek InstanceID:A_ARG_TYPE_InstanceID Unit:A_ARG_TYPE_SeekMode Target:A_ARG_TYPE_SeekTarget >",
    "Next InstanceID:A_ARG_TYPE_InstanceID >", "Previous InstanceID:A_ARG_TYPE_InstanceID >", NULL};
static const char *const RCS[] = {
    "ListPresets InstanceID:A_ARG_TYPE_InstanceID > CurrentPresetNameList:PresetNameList",
    "SelectPreset InstanceID:A_ARG_TYPE_InstanceID PresetName:A_ARG_TYPE_PresetName >",
    "GetVolume InstanceID:A_ARG_TYPE_InstanceID Channel:A_ARG_TYPE_Channel > CurrentVolume:Volume",
    "SetVolume InstanceID:A_ARG_TYPE_InstanceID Channel:A_ARG_TYPE_Channel DesiredVolume:Volume >",
    "GetMute InstanceID:A_ARG_TYPE_InstanceID Channel:A_ARG_TYPE_Channel > CurrentMute:Mute",
    "SetMute InstanceID:A_ARG_TYPE_InstanceID Channel:A_ARG_TYPE_Channel DesiredMute:Mute >", NULL};
static const char *const CMS[] = {
    "GetProtocolInfo > Source:SourceProtocolInfo Sink:SinkProtocolInfo",
    "GetCurrentConnectionIDs > ConnectionIDs:CurrentConnectionIDs",
    "GetCurrentConnectionInfo ConnectionID:A_ARG_TYPE_ConnectionID > RcsID:A_ARG_TYPE_RcsID AVTransportID:A_ARG_TYPE_AVTransportID ProtocolInfo:A_ARG_TYPE_ProtocolInfo PeerConnectionManager:A_ARG_TYPE_ConnectionManager PeerConnectionID:A_ARG_TYPE_ConnectionID Direction:A_ARG_TYPE_Direction Status:A_ARG_TYPE_ConnectionStatus", NULL};
static const struct { const char *path, *type, *id; const char *const *actions; } SERVICE[] = {
    {"avt", U "service:AVTransport:1", "AVTransport", AVT},
    {"rcs", U "service:RenderingControl:1", "RenderingControl", RCS},
    {"cms", U "service:ConnectionManager:1", "ConnectionManager", CMS}};

static void scpd(struct request *r, int which) {
    struct text t = {0}, vars = {0};
    text_add(&t, "%s", SCPD_HEAD);
    for (const char *const *a = SERVICE[which].actions; *a; a++) {
        char b[1024], *save = NULL;
        int out = 0;
        snprintf(b, sizeof b, "%s", *a);
        const char *w = strtok_r(b, " ", &save);
        text_add(&t, "<action><name>%s</name><argumentList>", w);
        while ((w = strtok_r(NULL, " ", &save))) {
            if (*w == '>') { out = 1; continue; }
            const char *c = strchr(w, ':');
            char mark[80];
            text_add(&t, "<argument><name>%.*s</name><direction>%s</direction><relatedStateVariable>%s</relatedStateVariable></argument>", (int)(c - w), w, out ? "out" : "in", c + 1);
            snprintf(mark, sizeof mark, "<name>%s</name>", c + 1);
            if (vars.s && strstr(vars.s, mark)) continue;
            text_add(&vars, "<stateVariable sendEvents=\"no\">%s", mark);
            if (!strcmp(c + 1, "Volume")) text_add(&vars, "<dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange>");
            else if (!strcmp(c + 1, "Mute")) text_add(&vars, "<dataType>boolean</dataType>");
            else if (!strcmp(c + 1, "A_ARG_TYPE_InstanceID")) text_add(&vars, "<dataType>ui4</dataType>");
            else if (!strcmp(c + 1, "A_ARG_TYPE_SeekMode")) text_add(&vars, "<dataType>string</dataType><allowedValueList><allowedValue>REL_TIME</allowedValue><allowedValue>ABS_TIME</allowedValue><allowedValue>TRACK_NR</allowedValue></allowedValueList>");
            else if (!strcmp(c + 1, "TransportState")) text_add(&vars, "<dataType>string</dataType><allowedValueList><allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue><allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>TRANSITIONING</allowedValue><allowedValue>NO_MEDIA_PRESENT</allowedValue></allowedValueList>");
            else text_add(&vars, "<dataType>string</dataType>");
            text_add(&vars, "</stateVariable>");
        }
        text_add(&t, "</argumentList></action>");
    }
    text_add(&t, "</actionList><serviceStateTable>%s", vars.s);
    if (which < 2) text_add(&t, "<stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>");
    text_add(&t, "</serviceStateTable></scpd>");
    reply(r, 200, "text/xml; charset=\"utf-8\"", NULL, t.s, t.n);
    free(t.s);
    free(vars.s);
}

static void description(struct request *r) {
    struct text t = {0};
    char name[128];
    pip_name(name, sizeof name);
    text_add(&t, "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion><device>"
        "<deviceType>" U "device:MediaRenderer:1</deviceType><friendlyName>");
    text_xml(&t, name);
    text_add(&t, "</friendlyName><manufacturer>ps5-pip</manufacturer><modelName>ps5-pip</modelName><modelNumber>" PIP_VERSION "</modelNumber>"
        "<UDN>uuid:%s</UDN><dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC><serviceList>", uuid);
    for (int i = 0; i < 3; i++)
        text_add(&t, "<service><serviceType>%s</serviceType><serviceId>urn:upnp-org:serviceId:%s</serviceId><SCPDURL>/dlna/%s.xml</SCPDURL><controlURL>/dlna/%s</controlURL><eventSubURL>/dlna/%s/events</eventSubURL></service>",
                 SERVICE[i].type, SERVICE[i].id, SERVICE[i].path, SERVICE[i].path, SERVICE[i].path);
    text_add(&t, "</serviceList></device></root>");
    reply(r, 200, "text/xml; charset=\"utf-8\"", NULL, t.s, t.n);
    free(t.s);
}

/* ---- control ---- */

static struct { pthread_mutex_t lock; char url[2048], meta[8192], title[256], subs[2048]; int played; } set = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void unescape(char *s) {
    static const struct { const char *e; char c; } E[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&amp;", '&'}, {"&#38;", '&'}, {"&#39;", '\''}};
    char *o = s;
    while (*s) {
        size_t i = 0;
        for (; *s == '&' && i < sizeof E / sizeof *E; i++) if (!strncmp(s, E[i].e, strlen(E[i].e))) break;
        if (*s == '&' && i < sizeof E / sizeof *E) { *o++ = E[i].c; s += strlen(E[i].e); } else *o++ = *s++;
    }
    *o = 0;
}
/* The text of the first <name> or <x:name>. */
static int element(const char *xml, const char *name, char *out, size_t n) {
    const size_t l = strlen(name);
    out[0] = 0;
    for (const char *s = xml; (s = strstr(s, name)); s += l) {
        const char *b = s;
        while (b > xml && b[-1] != '<' && (isalnum((unsigned char)b[-1]) || b[-1] == ':' || b[-1] == '-' || b[-1] == '_')) b--;
        if (b == xml || b[-1] != '<' || (b != s && s[-1] != ':') || !strchr("> \t\r\n/", s[l])) continue;
        const char *a = strchr(s, '>');
        if (!a || a[-1] == '/') return a != NULL;
        const char *e = strstr(++a, "</");
        if (!e) return 0;
        snprintf(out, n, "%.*s", (int)(e - a < (long)n ? e - a : (long)n - 1), a);
        unescape(out);
        return 1;
    }
    return 0;
}
/* The address of subtitles in the description of a video: every app has its own way to say it. */
static void subtitles(const char *meta, char *out, size_t n) {
    static const char *const kind[] = {"srt", "subrip", "vtt", "ass", "ssa", "subtitle", "smi"};
    if ((element(meta, "CaptionInfoEx", out, n) || element(meta, "CaptionInfo", out, n)) && !strncasecmp(out, "http", 4)) return;
    const char *s = strstr(meta, "subtitleFileUri=\"");
    if (s) {
        s += 17;
        snprintf(out, n, "%.*s", (int)strcspn(s, "\""), s);
        unescape(out);
        if (!strncasecmp(out, "http", 4)) return;
    }
    for (s = meta; (s = strstr(s, "<res")); s += 4) {
        const char *e = strchr(s, '>'), *p = strstr(s, "protocolInfo=\"");
        char info[128];
        if (!e || !p || p > e) continue;
        snprintf(info, sizeof info, "%.*s", (int)strcspn(p + 14, "\""), p + 14);
        for (size_t i = 0; i < sizeof kind / sizeof *kind; i++) {
            const char *k = strcasestr(info, kind[i]);
            if (!k || (k > info && isalpha((unsigned char)k[-1]))) continue;   /* not "passthrough" */
            snprintf(out, n, "%.*s", (int)strcspn(e + 1, "<"), e + 1);
            unescape(out);
            if (!strncasecmp(out, "http", 4)) return;
        }
    }
    out[0] = 0;
}
static void clock_text(double s, char *o, size_t n) {
    const long t = s > 0 ? (long)s : 0;
    snprintf(o, n, "%ld:%02ld:%02ld", t / 3600, t / 60 % 60, t % 60);
}
static const char *transport(int state) {
    return state == PIP_PLAYING ? "PLAYING" : state == PIP_PAUSED ? "PAUSED_PLAYBACK" : state == PIP_LOADING || state == PIP_BUFFERING ? "TRANSITIONING" : set.url[0] ? "STOPPED" : "NO_MEDIA_PRESENT";
}

const char *dlna_state(int state) { return transport(state); }

static void start_set(double at) {
    char *url = malloc(sizeof set.url), *title = malloc(sizeof set.title), *subs = malloc(sizeof set.subs);
    pthread_mutex_lock(&set.lock);
    strcpy(url, set.url);
    strcpy(title, set.title);
    strcpy(subs, set.subs);
    set.played = 1;
    pthread_mutex_unlock(&set.lock);
    const struct pip_request q = {.url = url, .title = title, .subs = subs, .start = at,
        .headers = "transferMode.dlna.org: Streaming\r\n"};
    if (url[0]) player_play(&q);
    free(url);
    free(title);
    free(subs);
}

static void control(struct request *r, int which) {
    static const char SINK[] = "http-get:*:video/mp4:*,http-get:*:video/x-matroska:*,http-get:*:video/webm:*,http-get:*:video/mpeg:*,http-get:*:video/mp2t:*,http-get:*:video/vnd.dlna.mpeg-tts:*,"
        "http-get:*:video/avi:*,http-get:*:video/x-msvideo:*,http-get:*:video/quicktime:*,http-get:*:video/x-flv:*,http-get:*:application/x-mpegURL:*,http-get:*:application/vnd.apple.mpegurl:*,"
        "http-get:*:audio/mpeg:*,http-get:*:audio/mp4:*,http-get:*:audio/flac:*,http-get:*:audio/ogg:*,http-get:*:audio/wav:*,http-get:*:video/*:*,http-get:*:audio/*:*";
    const char *hash = strrchr(r->action, '#');
    char act[64] = "", v[2048], a[32], b[32];
    struct pip_status *s = malloc(sizeof *s);
    struct text o = {0};
    int error = 0;
    if (!s) return;
    if (hash) snprintf(act, sizeof act, "%.*s", (int)strcspn(hash + 1, "\""), hash + 1);
    if (strncmp(act, "Get", 3)) web_log("dlna: %s %s (%s)", r->peer, act, r->agent);
    player_status(s);
    text_add(&o, "%s", "");
#define IS(x) !strcmp(act, x)
#define OUT(k, val) (text_add(&o, "<" k ">"), text_xml(&o, val), text_add(&o, "</" k ">"))
    clock_text(s->position, a, sizeof a);
    clock_text(s->duration, b, sizeof b);
    if (which == 0) {
        if (IS("SetAVTransportURI")) {
            char *meta = malloc(sizeof set.meta), title[256] = "";
            element(r->body, "CurrentURI", v, sizeof v);
            element(r->body, "CurrentURIMetaData", meta, sizeof set.meta);
            element(meta, "title", title, sizeof title);
            if (strncasecmp(v, "http://", 7) && strncasecmp(v, "https://", 8)) error = 716;
            else {
                pthread_mutex_lock(&set.lock);
                web_fix_url(v, r->peer, set.url, sizeof set.url);
                snprintf(set.meta, sizeof set.meta, "%s", meta);
                snprintf(set.title, sizeof set.title, "%s", title);
                web_plain(set.title);
                web_log("dlna: address %s, about it: %.700s", v, meta);
                subtitles(meta, v, sizeof v);
                if (v[0]) web_fix_url(v, r->peer, set.subs, sizeof set.subs); else set.subs[0] = 0;
                set.played = 0;
                pthread_mutex_unlock(&set.lock);
                /* Already playing: the new address replaces it at once, as TVs do. */
                if (s->state == PIP_PLAYING || s->state == PIP_LOADING || s->state == PIP_BUFFERING) start_set(0);
            }
            free(meta);
        } else if (IS("Play")) {
            if (s->state == PIP_PAUSED && set.played) player_pause(0);
            else if (!set.played || s->state == PIP_IDLE || s->state == PIP_ENDED || s->state == PIP_FAILED) { if (set.url[0]) start_set(0); else error = 701; }
        } else if (IS("Pause")) player_pause(1);
        else if (IS("Stop")) { player_stop(); set.played = 0; }
        else if (IS("Seek")) {
            int h = 0, m = 0;
            double sec = 0;
            element(r->body, "Unit", v, sizeof v);
            const int time = !strcmp(v, "REL_TIME") || !strcmp(v, "ABS_TIME");
            element(r->body, "Target", v, sizeof v);
            if (!time) error = 710; else if (sscanf(v, "%d:%d:%lf", &h, &m, &sec) != 3) error = 711; else player_seek(h * 3600 + m * 60 + sec);
        } else if (IS("GetTransportInfo")) { OUT("CurrentTransportState", transport(s->state)); OUT("CurrentTransportStatus", s->state == PIP_FAILED ? "ERROR_OCCURRED" : "OK"); OUT("CurrentSpeed", "1"); }
        else if (IS("GetPositionInfo")) {
            OUT("Track", set.url[0] ? "1" : "0"); OUT("TrackDuration", b); OUT("TrackMetaData", set.meta); OUT("TrackURI", set.url);
            OUT("RelTime", a); OUT("AbsTime", a); OUT("RelCount", "2147483647"); OUT("AbsCount", "2147483647");
        } else if (IS("GetMediaInfo")) {
            OUT("NrTracks", set.url[0] ? "1" : "0"); OUT("MediaDuration", b); OUT("CurrentURI", set.url); OUT("CurrentURIMetaData", set.meta); OUT("NextURI", ""); OUT("NextURIMetaData", "");
            OUT("PlayMedium", "NETWORK"); OUT("RecordMedium", "NOT_IMPLEMENTED"); OUT("WriteStatus", "NOT_IMPLEMENTED");
        } else if (IS("GetDeviceCapabilities")) { OUT("PlayMedia", "NETWORK"); OUT("RecMedia", "NOT_IMPLEMENTED"); OUT("RecQualityModes", "NOT_IMPLEMENTED"); }
        else if (IS("GetTransportSettings")) { OUT("PlayMode", "NORMAL"); OUT("RecQualityMode", "NOT_IMPLEMENTED"); }
        else if (IS("GetCurrentTransportActions")) OUT("Actions", "Play,Pause,Stop,Seek");
        else if (!IS("SetNextAVTransportURI") && !IS("Next") && !IS("Previous")) error = 401;
    } else if (which == 1) {
        char num[16];
        snprintf(num, sizeof num, "%d", s->volume);
        if (IS("GetVolume")) OUT("CurrentVolume", num);
        else if (IS("SetVolume")) { element(r->body, "DesiredVolume", v, sizeof v); player_volume(atoi(v)); }
        else if (IS("GetMute")) OUT("CurrentMute", s->muted ? "1" : "0");
        else if (IS("SetMute")) { element(r->body, "DesiredMute", v, sizeof v); player_mute(v[0] == '1' || (v[0] | 32) == 't' || (v[0] | 32) == 'y'); }
        else if (IS("ListPresets")) OUT("CurrentPresetNameList", "FactoryDefaults");
        else if (!IS("SelectPreset")) error = 401;
    } else {
        if (IS("GetProtocolInfo")) { OUT("Source", ""); OUT("Sink", SINK); }
        else if (IS("GetCurrentConnectionIDs")) OUT("ConnectionIDs", "0");
        else if (IS("GetCurrentConnectionInfo")) {
            OUT("RcsID", "0"); OUT("AVTransportID", "0"); OUT("ProtocolInfo", ""); OUT("PeerConnectionManager", ""); OUT("PeerConnectionID", "-1"); OUT("Direction", "Input"); OUT("Status", "OK");
        } else error = 401;
    }
    struct text t = {0};
    text_add(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>");
    if (error) text_add(&t, "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>%d</errorCode><errorDescription>Failed</errorDescription></UPnPError></detail></s:Fault>", error);
    else text_add(&t, "<u:%sResponse xmlns:u=\"%s\">%s</u:%sResponse>", act, SERVICE[which].type, o.s, act);
    text_add(&t, "</s:Body></s:Envelope>");
    reply(r, error ? 500 : 200, "text/xml; charset=\"utf-8\"", "EXT:\r\n", t.s, t.n);
    free(t.s);
    free(o.s);
    free(s);
}

/* ---- events ---- */

static struct sub { char sid[64], host[64], path[256]; int port, service; unsigned seq; time_t until; int fresh; } subs[12];
static pthread_mutex_t subs_lock = PTHREAD_MUTEX_INITIALIZER;

static void subscribe(struct request *r, int which) {
    char extra[160];
    pthread_mutex_lock(&subs_lock);
    struct sub *s = NULL;
    if (r->sid[0]) { for (int i = 0; i < 12; i++) if (subs[i].until && !strcmp(subs[i].sid, r->sid)) s = &subs[i]; }
    else {
        char host[64] = "", path[256] = "/";
        int port = 80;
        const char *c = strstr(r->callback, "http://");
        if (c && (sscanf(c, "http://%63[0-9.]:%d%255[^>]", host, &port, path) >= 2 || sscanf(c, "http://%63[0-9.]%255[^>]", host, path) >= 1) && !strcmp(host, r->peer)) {
            for (int i = 0; i < 12; i++) if (!s || subs[i].until < s->until) s = &subs[i];
            memset(s, 0, sizeof *s);
            snprintf(s->sid, sizeof s->sid, "uuid:%08x-0000-1000-8000-%012llx", (unsigned)time(NULL), (unsigned long long)(uintptr_t)s ^ (unsigned long long)rand());
            snprintf(s->host, sizeof s->host, "%s", host);
            snprintf(s->path, sizeof s->path, "%s", path);
            s->port = port;
            s->service = which;
            s->fresh = 1;
        }
    }
    if (s) { s->until = time(NULL) + 1800; snprintf(extra, sizeof extra, "SID: %s\r\nTIMEOUT: Second-1800\r\n", s->sid); }
    pthread_mutex_unlock(&subs_lock);
    if (s) reply(r, 200, "text/plain", extra, "", 0); else reply(r, 400, "text/plain", NULL, "", 0);
}
static void unsubscribe(struct request *r) {
    pthread_mutex_lock(&subs_lock);
    for (int i = 0; i < 12; i++) if (!strcmp(subs[i].sid, r->sid)) subs[i].until = 0;
    pthread_mutex_unlock(&subs_lock);
    reply(r, 200, "text/plain", NULL, "", 0);
}

static void notify(const struct sub *s, const struct pip_status *st) {
    struct text x = {0}, b = {0}, t = {0};
    char dur[32];
    clock_text(st->duration, dur, sizeof dur);
    if (s->service == 0) {
        text_add(&x, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\"><TransportState val=\"%s\"/><TransportStatus val=\"OK\"/><CurrentTransportActions val=\"Play,Pause,Stop,Seek\"/><CurrentTrackDuration val=\"%s\"/><AVTransportURI val=\"", transport(st->state), dur);
        text_xml(&x, set.url);
        text_add(&x, "\"/></InstanceID></Event>");
    } else if (s->service == 1)
        text_add(&x, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\"><Volume channel=\"Master\" val=\"%d\"/><Mute channel=\"Master\" val=\"%d\"/></InstanceID></Event>", st->volume, st->muted);
    text_add(&b, "<?xml version=\"1.0\"?><e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\"><e:property>");
    if (x.s) { text_add(&b, "<LastChange>"); text_xml(&b, x.s); text_add(&b, "</LastChange>"); } else text_add(&b, "<CurrentConnectionIDs>0</CurrentConnectionIDs>");
    text_add(&b, "</e:property></e:propertyset>");
    text_add(&t, "NOTIFY %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nContent-Length: %zu\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: %s\r\nSEQ: %u\r\nConnection: close\r\n\r\n%s",
             s->path, s->host, s->port, b.n, s->sid, s->seq, b.s);
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)s->port)};
    inet_pton(AF_INET, s->host, &a.sin_addr);
    const struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char junk[256];
    if (!connect(fd, (struct sockaddr *)&a, sizeof a) && send(fd, t.s, t.n, 0) > 0) recv(fd, junk, sizeof junk, 0);
    close(fd);
    free(x.s);
    free(b.s);
    free(t.s);
}

static void *events_thread(void *arg) {
    (void)arg;
    int state = -1, volume = -1, muted = -1, duration = -1;
    struct pip_status *st = malloc(sizeof *st);
    while (st && !web_quit) {
        usleep(400000);
        player_status(st);
        const int avt = st->state != state || (int)st->duration != duration, rcs = st->volume != volume || st->muted != muted;
        state = st->state; duration = (int)st->duration; volume = st->volume; muted = st->muted;
        for (int i = 0; i < 12; i++) {
            pthread_mutex_lock(&subs_lock);
            struct sub s = subs[i];
            const int send_it = s.until > time(NULL) && (s.fresh || (s.service == 0 && avt) || (s.service == 1 && rcs));
            if (send_it) { subs[i].fresh = 0; subs[i].seq++; }
            pthread_mutex_unlock(&subs_lock);
            if (send_it) notify(&s, st);
        }
    }
    free(st);
    return NULL;
}

int dlna_request(struct request *r) {
    if (strncmp(r->path, "/dlna/", 6)) return 0;
    const char *p = r->path + 6;
    if (!strcmp(p, "device.xml")) { description(r); return 1; }
    for (int i = 0; i < 3; i++) {
        const size_t l = strlen(SERVICE[i].path);
        if (strncmp(p, SERVICE[i].path, l)) continue;
        if (!strcmp(p + l, ".xml")) { scpd(r, i); return 1; }
        if (!p[l] && !strcmp(r->method, "POST")) { control(r, i); return 1; }
        if (!strcmp(p + l, "/events")) { if (!strcmp(r->method, "SUBSCRIBE")) subscribe(r, i); else unsubscribe(r); return 1; }
    }
    return 0;
}

/* ---- discovery ---- */

static int ssdp = -1;

/* The addon Cast shows itself for both of us as long as it says so. Also hidden for the first seconds, so
 * that phones do not list us for a moment before it has found us. */
static struct { pthread_mutex_t lock; double until; char name[160]; } front = {.lock = PTHREAD_MUTEX_INITIALIZER};
static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
void dlna_front(const char *name) {
    pthread_mutex_lock(&front.lock);
    front.until = seconds() + 8;
    snprintf(front.name, sizeof front.name, "%s", name);
    pthread_mutex_unlock(&front.lock);
}
static int hidden(void) {
    pthread_mutex_lock(&front.lock);
    const int is = seconds() < front.until;
    pthread_mutex_unlock(&front.lock);
    return is;
}
int pip_front(char *out, size_t n) {
    pthread_mutex_lock(&front.lock);
    const int is = seconds() < front.until && front.name[0];
    if (is) snprintf(out, n, "%s", front.name);
    pthread_mutex_unlock(&front.lock);
    return is;
}

/* Our address on the way to `to`. */
static int own_address(const struct sockaddr_in *to, char *o, socklen_t n) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    const int ok = fd >= 0 && !connect(fd, (const struct sockaddr *)to, sizeof *to) && !getsockname(fd, (struct sockaddr *)&a, &l) && a.sin_addr.s_addr && inet_ntop(AF_INET, &a.sin_addr, o, n);
    if (fd >= 0) close(fd);
    return ok ? 0 : -1;
}
static void name_of(int i, char *nt, size_t n, char *usn, size_t m) {
    if (i == 1) { snprintf(nt, n, "uuid:%s", uuid); snprintf(usn, m, "uuid:%s", uuid); }
    else { snprintf(nt, n, "%s", TYPES[i]); snprintf(usn, m, "uuid:%s::%s", uuid, TYPES[i]); }
}
static void announce(const char *what) {
    struct sockaddr_in g = {.sin_family = AF_INET, .sin_port = htons(1900)};
    char ip[32], nt[96], usn[192], m[768];
    inet_pton(AF_INET, GROUP, &g.sin_addr);
    if (ssdp < 0 || own_address(&g, ip, sizeof ip)) return;
    for (int i = 0; i < 6; i++) {
        name_of(i, nt, sizeof nt, usn, sizeof usn);
        const int n = snprintf(m, sizeof m, "NOTIFY * HTTP/1.1\r\nHOST: " GROUP ":1900\r\nCACHE-CONTROL: max-age=1800\r\nLOCATION: http://%s:%d/dlna/device.xml\r\nNT: %s\r\nNTS: ssdp:%s\r\nSERVER: FreeBSD/11 UPnP/1.0 ps5-pip/" PIP_VERSION "\r\nUSN: %s\r\n\r\n", ip, web_port, nt, what, usn);
        sendto(ssdp, m, (size_t)n, 0, (struct sockaddr *)&g, sizeof g);
    }
}
static int ssdp_open(void) {
    const int on = 1, ttl = 2;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(1900), .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct ip_mreq q;
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
#endif
    inet_pton(AF_INET, GROUP, &q.imr_multiaddr);
    q.imr_interface.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a)) { perror("dlna: port 1900"); close(fd); return -1; }
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &q, sizeof q)) { perror("dlna: group"); close(fd); return -1; }
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    const struct timeval tv = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}
static void *ssdp_thread(void *arg) {
    (void)arg;
    time_t last = 0;
    int away = 1;
    while (!web_quit) {
        if (ssdp < 0) { if ((ssdp = ssdp_open()) < 0) { sleep(15); continue; } last = 0; }
        if (hidden() != away) {
            away = !away;
            if (away) announce("byebye"); else last = 0;
            web_log("dlna: %s", away ? "the addon Cast shows itself for both" : "shows itself");
        }
        if (!away && time(NULL) - last > 300) { last = time(NULL); announce("alive"); }
        char b[2048], st[256] = "", ip[32], nt[96], usn[192], m[768];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        const ssize_t n = recvfrom(ssdp, b, sizeof b - 1, 0, (struct sockaddr *)&from, &fl);
        if (n <= 0) {
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { close(ssdp); ssdp = -1; sleep(2); } /* after rest mode */
            continue;
        }
        b[n] = 0;
        if (away || strncmp(b, "M-SEARCH", 8)) continue;
        for (char *l = strstr(b, "\r\n"); l; l = strstr(l + 2, "\r\n"))
            if (!strncasecmp(l + 2, "st:", 3)) sscanf(l + 5, " %255[^\r\n]", st);
        if (own_address(&from, ip, sizeof ip)) continue;
        for (int i = 0; i < 6; i++) {
            name_of(i, nt, sizeof nt, usn, sizeof usn);
            if (strcmp(st, "ssdp:all") && strcmp(st, nt)) continue;
            const int k = snprintf(m, sizeof m, "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: http://%s:%d/dlna/device.xml\r\nSERVER: FreeBSD/11 UPnP/1.0 ps5-pip/" PIP_VERSION "\r\nST: %s\r\nUSN: %s\r\n\r\n", ip, web_port, nt, usn);
            sendto(ssdp, m, (size_t)k, 0, (struct sockaddr *)&from, sizeof from);
        }
    }
    return NULL;
}

void dlna_start(void) {
    front.until = seconds() + 4;
    /* Always the same name for this console, so that apps remember it. */
    char host[128] = "ps5";
    uint64_t h = 14695981039346656037ull;
    gethostname(host, sizeof host - 1);
    for (const char *s = host; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull;
    snprintf(uuid, sizeof uuid, "5ca1ab1e-0050-4950-8000-%012llx", (unsigned long long)(h & 0xffffffffffffull));
    pthread_t t;
    if (!pthread_create(&t, NULL, ssdp_thread, NULL)) pthread_detach(t);
    if (!pthread_create(&t, NULL, events_thread, NULL)) pthread_detach(t);
}
void dlna_stop(void) { announce("byebye"); }
