#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xpresent.h>
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>
#include <jsc/jsc.h>

#include "backend.h"
#include "keybinds.h"
#include "osd.h"
#include "props_store.h"
#include "we_audio.h"
#include "we_pulse.h"
#include "web.h"
#include "web_dir.h"
#include "web_dir_scan.h"
#include "web_http.h"
#include "web_props.h"
#include "web_wpe_platform.h"
#include "web_wpe_settings.h"
#include "x11.h"

enum {
  XW_MEDIA_PROPS = 0,
  XW_MEDIA_THUMB,
  XW_MEDIA_PLAYBACK,
  XW_MEDIA_TIMELINE,
  XW_MEDIA_STATUS,
  XW_MEDIA_KINDS
};

/* Last delivered file list for one WE directory property (fetchall mode).
 * Paths are canonical absolute paths; urls are what the page received, so a
 * removed file can still be identified after its directory disappears. */
typedef struct {
  char name[128];
  char **files;
  char **urls;
  int n;
} XWWebDirState;

typedef struct {
  XWWindow *win;
  XWWpeDisplay *wpe_display;
  WebKitWebView *view;
  WebKitWebContext *wctx;
  WebKitNetworkSession *nsession;
  char *path;
  char root_dir[1024]; /* dir mode: absolute wallpaper root ("" when unused) */
  char entry[256];     /* dir mode: entry file, always index.html */
  XWWebHttp *http;     /* dir mode: localhost server for root_dir (NULL off) */
  int migrating;       /* file:// -> http storage migration: 0 off,
                        * 1 file dump pending, 2 http restore pending,
                        * 3 post-restore reload */
  char *mig_json;      /* dumped file-origin localStorage (stage 2) */
  int origin_from_port; /* old loopback origin carried over this start */
  int origin_to_port;   /* current loopback origin (URL rewrite target) */
  int origin_rewrite_added; /* document-start port rewrite script installed */
  int want_audio;      /* page called wallpaperRegisterAudioListener */
  unsigned media_want; /* bit per wallpaperRegisterMedia*Listener kind */
  uint64_t media_seen[XW_MEDIA_KINDS];
  char last_audio[2048]; /* last JSON pushed to __xwAudioPush (dedup) */
  int has_audio;         /* last_audio valid; cleared on (re)registration */
  int dead;            /* web_destroy in progress: ignore late signals */
  int crash_count;     /* terminations inside the current 60s window */
  uint64_t crash_first_ms;
  /* runtime audio control, kept here so it survives page navigations */
  double ctl_volume;   /* 0..100, the master level the user asked for */
  int ctl_muted;
  int ctl_paused;
  int ctl_quiet;       /* transient lock-screen mute: no pause, no state */
  int ctl_started;     /* 0 = leave the page's own mixing alone */
  int auto_paused;     /* system pause (DPMS off or fullscreen), independent of ctl_paused */
  int auto_hide;       /* hide window while paused (DPMS only; fullscreen freezes) */
  int no_accel;        /* --no-accel: software compositing for this view */
  double fps;          /* --fps: frame limit advertised to the page (0 = unset) */
  /* WE user properties from <root>/project.json (dir mode only) plus
   * runtime overrides set via --set-property (replayed after each load). */
  XWWebProp *props;
  int n_props;
  XWWebProp *over;
  int n_over;
  char *prop_json;      /* last project.json text, for combo label lookups */
  size_t prop_json_len;
  XWWebDirState *dir_state;
  int n_dir_state;
} WebCtx;

/* Process-wide registry of live web wallpapers (main thread only:
 * attach/destroy/message-handler/push all run on the GLib main thread). */
static WebCtx **g_views = NULL;
static int g_nviews = 0;
static int web_eval_count;
static int web_media_eval_count;

int xw_web_we_eval_count(void) { return web_eval_count; }
int xw_web_media_eval_count(void) { return web_media_eval_count; }

static void web_notify_listener_state(WebCtx *ctx);
static void web_dir_state_free(WebCtx *ctx);
static void web_dir_refresh(WebCtx *ctx, const char *name);
static void web_dir_refresh_all(WebCtx *ctx);

static void web_reg_add(WebCtx *ctx) {
  WebCtx **v = realloc(g_views, sizeof(*v) * (g_nviews + 1));
  if (!v)
    return;
  g_views = v;
  g_views[g_nviews++] = ctx;
}

static void web_reg_remove(WebCtx *ctx) {
  for (int i = 0; i < g_nviews; i++) {
    if (g_views[i] == ctx) {
      g_views[i] = g_views[g_nviews - 1];
      g_nviews--;
      return;
    }
  }
}

int xw_web_we_want(void) {
  for (int i = 0; i < g_nviews; i++)
    if (g_views[i]->want_audio && !g_views[i]->auto_paused)
      return 1;
  return 0;
}

void xw_web_we_push(const float bins[128]) {
  if (!bins || !xw_web_we_want())
    return;
  char json[2048];
  if (xw_we_audio_format(bins, json, sizeof(json)) != 0)
    return;
  char *js = g_strdup_printf("__xwAudioPush(%s)", json);
  if (!js)
    return;
  for (int i = 0; i < g_nviews; i++) {
    if (g_views[i]->want_audio && g_views[i]->view &&
        !g_views[i]->auto_paused) {
      if (g_views[i]->has_audio &&
          strcmp(g_views[i]->last_audio, json) == 0)
        continue;
      snprintf(g_views[i]->last_audio, sizeof(g_views[i]->last_audio),
               "%s", json);
      g_views[i]->has_audio = 1;
      web_eval_count++;
      webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(g_views[i]->view),
                                           js, -1, NULL, NULL, NULL, NULL, NULL);
    }
  }
  g_free(js);
}

/* 1 while the web backend holds a reference to the shared Pulse monitor */
static int web_pulse_ref;

void xw_web_we_tick(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t now = (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
  static uint64_t last = 0;
  if (now - last < 33)
    return;
  last = now;
  if (!xw_web_we_want()) {
    /* Release only the reference this backend holds. The monitor is a
     * process-wide refcount, so stopping unconditionally would tear down
     * a capture a concurrent user still needs. */
    if (web_pulse_ref) {
      xw_we_pulse_stop();
      web_pulse_ref = 0;
    }
    return;
  }
  if (!web_pulse_ref && xw_we_pulse_start() == 0)
    web_pulse_ref = 1; /* failure just leaves a silent spectrum */
  float bins[128];
  if (xw_we_pulse_get(bins) == 0)
    xw_web_we_push(bins);
}

static gboolean web_block_context_menu(WebKitWebView *view,
                                       WebKitContextMenu *menu,
                                       WebKitHitTestResult *hit,
                                       gpointer ud) {
  /* A wallpaper is not a browser: never pop the default context menu. */
  (void)view;
  (void)menu;
  (void)hit;
  (void)ud;
  return TRUE;
}

/* Wallpaper pages are not browsers: no text selection, no HTML5 drag,
 * no grab cursors. Injected as USER-level stylesheet + document-start
 * script so author styles cannot override it and every navigation gets it.
 * Clicks, wheel and mousemove still reach the page (parallax / click
 * effects keep working); only the browser affordances are suppressed. */
static const char *kWallpaperCSS =
    "* { -webkit-user-select: none !important; user-select: none !important; "
    "-webkit-user-drag: none !important; cursor: default !important; }";
static const char *kWallpaperJS =
    "(function(){"
    "document.addEventListener('dragstart',function(e){"
    "e.preventDefault();e.stopPropagation();},true);"
    "document.addEventListener('selectstart',function(e){"
    "e.preventDefault();e.stopPropagation();},true);"
    "})();";

/* Wallpaper Engine audio shim: pages call
 * window.wallpaperRegisterAudioListener(cb) once (outside onload);
 * native pushes 128 floats via __xwAudioPush at ~20Hz. First registration
 * notifies native through the xwAudio message handler so silent/static
 * pages never start the Pulse capture. */
static const char *kAudioJS =
    "(function(){"
    "window.__xwAudioCBs=[];"
    "window.wallpaperRegisterAudioListener=function(cb){"
    "if(typeof cb!=='function')return;"
    "window.__xwAudioCBs.push(cb);"
    "try{window.webkit.messageHandlers.xwAudio.postMessage('on');}catch(e){}"
    "};"
    "window.__xwAudioPush=function(arr){"
    "var c=window.__xwAudioCBs;"
    "for(var i=0;i<c.length;i++){try{c[i](arr);}catch(e){}}"
    "};"
    "})();";

/* Wallpaper Engine media shim. Registration notifies native through the
 * xwMedia message handler so the daemon can start MPRIS only when a page
 * actually wants media data, and can replay the current snapshot after a
 * late registration. */
static const char *kMediaJS =
    "(function(){"
    "if(window.__xwMedia)return;"
    "var st=window.__xwMedia={props:[],thumb:[],playback:[],timeline:[],status:[]};"
    "function reg(kind,cb){"
    "if(typeof cb!=='function')return;"
    "st[kind].push(cb);"
    "try{window.webkit.messageHandlers.xwMedia.postMessage(kind);}catch(e){}"
    "}"
    "window.wallpaperRegisterMediaPropertiesListener=function(cb){reg('props',cb);};"
    "window.wallpaperRegisterMediaThumbnailListener=function(cb){reg('thumb',cb);};"
    "window.wallpaperRegisterMediaPlaybackListener=function(cb){reg('playback',cb);};"
    "window.wallpaperRegisterMediaTimelineListener=function(cb){reg('timeline',cb);};"
    "window.wallpaperRegisterMediaStatusListener=function(cb){reg('status',cb);};"
    "window.wallpaperMediaIntegration={"
    "PLAYBACK_PLAYING:0,PLAYBACK_PAUSED:1,PLAYBACK_STOPPED:2,"
    "playback:{PLAYING:0,PAUSED:1,STOPPED:2}};"
    "function emit(kind,arg){"
    "var c=st[kind];"
    "for(var i=0;i<c.length;i++){try{c[i](arg);}catch(e){}}"
    "}"
    "window.__xwMediaProps=function(o){emit('props',o);};"
    "window.__xwMediaThumb=function(o){emit('thumb',o);};"
    "window.__xwMediaPlayback=function(o){emit('playback',o);};"
    "window.__xwMediaTimeline=function(o){emit('timeline',o);};"
    "window.__xwMediaStatus=function(o){emit('status',o);};"
    "window.__xwRand=[];"
    "window.wallpaperRequestRandomFileForProperty=function(name,cb){"
    "if(typeof cb!=='function')return;"
    "var id=window.__xwRand.length;window.__xwRand.push(cb);"
    "try{window.webkit.messageHandlers.xwRandom.postMessage(id+'\\n'+name);}"
    "catch(e){}};"
    "window.__xwRandomFile=function(id,url){"
    "var cb=window.__xwRand[id];if(cb){try{cb(url);}catch(e){}}};"
    "})();";

/* WE globals xwallpaper cannot back with real hardware, stubbed so feature-
 * detecting pages keep running. window.cue stays undefined on purpose: WE
 * only defines it when iCUE is installed, so pages must feature-detect it.
 * wallpaperPluginListener is the page's own object and is never faked. */
static const char *kStubJS =
    "(function(){"
    "if(typeof window.wallpaperReady!=='function')"
    "window.wallpaperReady=function(){};"
    "window.wpPlugins=window.wpPlugins||{};"
    "if(!window.wpPlugins.led)window.wpPlugins.led={"
    "setAllDevicesByImageData:function(){return true;}};"
    "})();";

/* Runtime audio control. WebKit has no volume API, so the page is driven
 * from inside: every media element is held at the master level, including
 * ones created later, and Web Audio graphs are rerouted through a master
 * GainNode (pages using AudioContext ignore element volume entirely). The
 * level starts unset so a page's own mixing is untouched until the user
 * actually turns the volume. The daemon re-injects this on every navigation
 * and re-applies the level once the load finishes. */
static const char *kAudioCtlJS =
    "(function(){"
    "if(window.__xwCtl)return;"
    /* master 1 = leave the page's own level alone, 0 = silent. */
    "var st=window.__xwCtl={master:1,muted:false,started:false,els:[],gains:[],ctxs:[]};"
    "var vd=null;"
    "try{vd=Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype,'volume');}"
    "catch(x){}"
    "function eff(v){return st.muted?0:v*st.master;}"
    /* Detached elements are only reachable through this list, but a strong
     * reference keeps every `new Audio()` alive forever: pages that recreate
     * one per track/character grow without bound, and web_destroy then has to
     * tear down hundreds of GStreamer pipelines. Track them weakly and prune
     * dead entries whenever the list is used. */
    "function track(e){if(!e||e.__xwT)return;e.__xwT=1;"
    "try{st.els.push(new WeakRef(e));}catch(x){st.els.push(e);}"
    "if(st.els.length>256)liveEls();}"
    "function liveEls(){"
    "var out=[];"
    "for(var i=0;i<st.els.length;i++){"
    "var r=st.els[i],e=r&&typeof r.deref==='function'?r.deref():r;"
    "if(e)out.push(e);else st.els.splice(i--,1);}"
    "return out;}"
    "function trackCtx(c){if(!c||c.__xwCT)return;c.__xwCT=1;"
    "try{st.ctxs.push(new WeakRef(c));}catch(x){st.ctxs.push(c);}"
    "if(st.ctxs.length>32)liveCtxs();}"
    "function liveCtxs(){"
    "var out=[];"
    "for(var i=0;i<st.ctxs.length;i++){"
    "var r=st.ctxs[i],c=r&&typeof r.deref==='function'?r.deref():r;"
    "if(c)out.push(c);else st.ctxs.splice(i--,1);}"
    "return out;}"
    "function wrapCtx(name){try{var C=window[name];"
    "if(typeof C!=='function')return;"
    "window[name]=new Proxy(C,{construct:function(T,a,nt){"
    "var c=Reflect.construct(T,a,nt);trackCtx(c);return c;}});}catch(x){}}"
    "wrapCtx('AudioContext');wrapCtx('webkitAudioContext');"
    /* Freeze page time while auto-paused: keep the mapped window showing its
     * last frame instead of hiding it behind translucent fullscreen clients. */
    "var oST=window.setTimeout.bind(window),oSI=window.setInterval.bind(window),"
    "oCT=window.clearTimeout.bind(window),oCI=window.clearInterval.bind(window);"
    "var tseq=-1,timers={};"
    "function clearNT(t){if(!t.nid)return;if(t.repeat)oCI(t.nid);else oCT(t.nid);t.nid=0;}"
    "function schedT(id){var t=timers[id];if(!t||t.nid||st.frozen)return;"
    "if(t.repeat){t.nid=oSI(function(){if(st.frozen)return;"
    "try{t.fn.apply(null,t.args);}catch(x){}},t.delay);}"
    "else{t.nid=oST(function(){if(st.frozen)return;t.nid=0;delete timers[id];"
    "try{t.fn.apply(null,t.args);}catch(x){}},t.delay);}}"
    "function addT(rep){return function(fn,delay){"
    "if(typeof fn!=='function')return (rep?oSI:oST)(fn,delay);"
    "var id=tseq--;timers[id]={fn:fn,delay:delay||0,"
    "args:Array.prototype.slice.call(arguments,2),repeat:rep,nid:0};"
    "schedT(id);return id;};}"
    "window.setTimeout=addT(0);window.setInterval=addT(1);"
    "window.clearTimeout=function(id){if(id<0&&timers[id]){clearNT(timers[id]);"
    "delete timers[id];}else oCT(id);};"
    "window.clearInterval=function(id){if(id<0&&timers[id]){clearNT(timers[id]);"
    "delete timers[id];}else oCI(id);};"
    "var oRAF=window.requestAnimationFrame&&window.requestAnimationFrame.bind(window),"
    "oCRAF=window.cancelAnimationFrame&&window.cancelAnimationFrame.bind(window),"
    "rseq=-1,rafs={};"
    "function schedR(id){var r=rafs[id];if(!r||r.nid||st.frozen||!oRAF)return;"
    "r.nid=oRAF(function(ts){if(!rafs[id])return;r.nid=0;if(st.frozen)return;"
    "delete rafs[id];try{r.cb(ts);}catch(x){}});}"
    "if(oRAF){window.requestAnimationFrame=function(cb){"
    "var id=rseq--;rafs[id]={cb:cb,nid:0};schedR(id);return id;};"
    "window.cancelAnimationFrame=function(id){var r=rafs[id];"
    "if(r){if(r.nid)oCRAF(r.nid);delete rafs[id];}else oCRAF(id);};}"
    "function freezeAnims(){"
    "st.anims=[];"
    "try{var s=document.getElementById('__xwFreezeStyle');"
    "if(!s){s=document.createElement('style');s.id='__xwFreezeStyle';"
    "s.textContent='*,*::before,*::after{animation-play-state:paused!important;}';"
    "(document.head||document.documentElement||document).appendChild(s);}"
    "}catch(x){}"
    "try{if(document.getAnimations){var aa=document.getAnimations();"
    "for(var i=0;i<aa.length;i++){var a=aa[i];"
    "if(a.playState==='running'){try{a.pause();a.__xwWR=1;st.anims.push(a);}"
    "catch(x){}}}}}catch(x){}"
    "}"
    "function thawAnims(){"
    "try{var s=document.getElementById('__xwFreezeStyle');if(s)s.remove();}catch(x){}"
    "var aa=st.anims||[];st.anims=[];"
    "for(var i=0;i<aa.length;i++){var a=aa[i];"
    "if(a.__xwWR){a.__xwWR=0;try{a.play();}catch(x){}}}"
    "}"
    "window.__xwCtlFreeze=function(on){on=!!on;if(st.frozen===on)return;"
    "st.frozen=on;"
    "if(on){"
    "for(var id in timers)clearNT(timers[id]);"
    "if(oRAF)for(var id in rafs){var r=rafs[id];"
    "if(r.nid){oCRAF(r.nid);r.nid=0;}}"
    "freezeAnims();"
    "}else{"
    "thawAnims();"
    "if(oRAF)for(var id in rafs)schedR(id);"
    "for(var id in timers)schedT(id);"
    "}};"
    /* Compose rather than assign: __xwVol holds the level the page asked
     * for, so a page that keeps re-syncing its own BGM level (which is what
     * WE web wallpapers do) cannot undo the master. */
    "function apply(e){"
    "if(!e)return;"
    "track(e);"
    "try{"
    "var b=e.__xwVol;"
    "if(b===undefined){b=vd?vd.get.call(e):e.volume;e.__xwVol=b;}"
    "if(vd)vd.set.call(e,eff(b));else e.volume=eff(b);"
    "}catch(x){}"
    "}"
    "function all(){"
    "var n=document.querySelectorAll('audio,video');"
    "for(var i=0;i<n.length;i++)"
    "if(!n[i].__xwT)apply(n[i]);"
    "}"
    "function sync(){"
    "if(!st.started)return;"
    "all();"
    /* detached elements (new Audio()) are invisible to the DOM, so the
     * tracked list is the only way master reaches them at all */
    "var le=liveEls();"
    "for(var i=0;i<le.length;i++)apply(le[i]);"
    "var g=st.muted?0:st.master;"
    "for(var i=0;i<st.gains.length;i++)"
    "try{st.gains[i].gain.value=g;}catch(x){}"
    "}"
    "window.__xwCtlRaw=function(e){"
    "try{return vd?vd.get.call(e):e.volume;}catch(x){return -1;}};"
    "window.__xwCtlApply=function(master,muted){"
    "st.master=master;st.muted=!!muted;st.started=true;sync();};"
    "window.__xwCtlMedia=function(what,arg){"
    "function doit(e){"
    "try{"
    /* Only resume what we actually paused: a page that keeps firing
     * one-shot sounds while frozen must not have every <audio> replayed
     * from zero on thaw. */
    "if(what==='pause'){"
    "if(!e.paused&&!e.ended)e.__xwWasPlaying=1;"
    "e.pause();}"
    "else if(what==='play'){"
    "if(!e.__xwWasPlaying)return;"
    "e.__xwWasPlaying=0;"
    "var p=e.play();"
    "if(p&&p.catch)p.catch(function(){});}"
    "else if(what==='seek')e.currentTime=Math.max(0,e.currentTime+arg);"
    "}catch(x){}"
    "}"
    "var n=document.querySelectorAll('audio,video');"
    "for(var i=0;i<n.length;i++)doit(n[i]);"
    "var le=liveEls();"
    "for(var i=0;i<le.length;i++)doit(le[i]);"
    "var lc=liveCtxs();"
    "for(var i=0;i<lc.length;i++){"
    "var c=lc[i];try{"
    "if(what==='pause'){"
    "if(c.state==='running'){c.__xwWasRunning=1;"
    "var sp=c.suspend();if(sp&&sp.catch)sp.catch(function(){});}}"
    "else if(what==='play'){"
    "if(!c.__xwWasRunning)continue;"
    "c.__xwWasRunning=0;"
    "var rp=c.resume();if(rp&&rp.catch)rp.catch(function(){});}"
    "}catch(x){}}"
    "};"
    /* Everything above only holds if the page's own writes go through it. */
    "try{"
    "if(vd&&vd.configurable){"
    "Object.defineProperty(HTMLMediaElement.prototype,'volume',{"
    "configurable:true,enumerable:vd.enumerable,"
    "get:function(){"
    "return this.__xwVol===undefined?vd.get.call(this):this.__xwVol;},"
    "set:function(v){this.__xwVol=v;track(this);vd.set.call(this,eff(v));}"
    "});}"
    "}catch(x){}"
    "try{new MutationObserver(function(m){"
    "for(var i=0;i<m.length;i++){var a=m[i].addedNodes;"
    "for(var j=0;j<a.length;j++){var n=a[j];"
    "if(n.tagName==='AUDIO'||n.tagName==='VIDEO')apply(n);"
    "if(n.querySelectorAll){var d=n.querySelectorAll('audio,video');"
    "for(var k=0;k<d.length;k++)apply(d[k]);}}}"
    "}).observe(document.documentElement||document,"
    "{childList:true,subtree:true});}catch(x){}"
    "try{var op=HTMLMediaElement.prototype.play;"
    "HTMLMediaElement.prototype.play=function(){"
    "track(this);"
    "if(st.started)apply(this);"
    "return op.apply(this,arguments);};}catch(x){}"
    /* Web Audio: pages using an AudioContext ignore element volume entirely */
    "try{if(typeof AudioNode!=='undefined'&&window.AudioDestinationNode){"
    "var connect=AudioNode.prototype.connect;"
    "AudioNode.prototype.connect=function(dest){"
    "try{trackCtx(this.context);}catch(x){}"
    "try{"
    "if(!this.__xwM&&dest instanceof AudioDestinationNode){"
    "var c=this.context,g=c.createGain();"
    "g.__xwM=true;g.gain.value=(st.muted?0:st.master);"
    "st.gains.push(g);"
    "connect.call(g,dest);"
    "return connect.call(this,g);}"
    "}catch(x){}"
    "return connect.apply(this,arguments);};}}catch(x){}"
    "})();";

static void web_eval(WebCtx *ctx, const char *js) {
  if (!ctx || !ctx->view || !js)
    return;
  webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(ctx->view), js, -1, NULL,
                                      NULL, NULL, NULL, NULL);
}

static int web_media_eval(WebCtx *ctx, const char *js) {
  if (!ctx || !ctx->view || ctx->dead || !js)
    return -1;
  web_media_eval_count++;
  webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(ctx->view), js, -1, NULL,
                                      NULL, NULL, NULL, NULL);
  return 0;
}

static int web_media_send(WebCtx *ctx, const char *fn, const char *payload,
                          uint64_t *seen, uint64_t version) {
  char *js;
  if (!ctx || !fn || !payload)
    return -1;
  js = g_strdup_printf("__xwMedia%s(%s)", fn, payload);
  if (!js)
    return -1;
  if (web_media_eval(ctx, js) != 0) {
    g_free(js);
    return -1;
  }
  g_free(js);
  if (seen)
    *seen = version;
  return 0;
}

int xw_web_media_want(void) {
  for (int i = 0; i < g_nviews; i++)
    if (g_views[i]->media_want && !g_views[i]->auto_paused)
      return 1;
  return 0;
}

void xw_web_media_push(const XWMediaInfo *m) {
  char props[XW_WE_MEDIA_PROPS_JSON_MAX];
  char small[160];
  if (!m)
    return;
  for (int i = 0; i < g_nviews; i++) {
    WebCtx *ctx = g_views[i];
    int props_pushed = 0;
    if (!ctx->view || ctx->dead || ctx->auto_paused)
      continue;
    if ((ctx->media_want & (1u << XW_MEDIA_PROPS)) &&
        m->v_props > ctx->media_seen[XW_MEDIA_PROPS] &&
        xw_we_media_format_props(m, props, sizeof(props)) == 0)
      props_pushed = web_media_send(ctx, "Props", props,
                                    &ctx->media_seen[XW_MEDIA_PROPS],
                                    m->v_props) == 0;

    if ((ctx->media_want & (1u << XW_MEDIA_THUMB)) &&
        m->v_thumb > ctx->media_seen[XW_MEDIA_THUMB]) {
      size_t cap = m->thumbnail ? strlen(m->thumbnail) : 0;
      char *buf;
      if (!(m->thumbnail && strncmp(m->thumbnail, "data:", 5) == 0))
        cap *= 6;
      cap += 512;
      buf = g_malloc(cap);
      if (buf) {
        if (xw_we_media_format_thumb(m, buf, cap) == 0)
          (void)web_media_send(ctx, "Thumb", buf,
                               &ctx->media_seen[XW_MEDIA_THUMB], m->v_thumb);
        g_free(buf);
      }
    }

    if ((ctx->media_want & (1u << XW_MEDIA_PLAYBACK)) &&
        m->v_playback > ctx->media_seen[XW_MEDIA_PLAYBACK] &&
        xw_we_media_format_playback(m, small, sizeof(small)) == 0)
      (void)web_media_send(ctx, "Playback", small,
                           &ctx->media_seen[XW_MEDIA_PLAYBACK],
                           m->v_playback);

    /* The target wallpaper zeroes its timeline in the properties callback,
     * so every props push must be followed by a timeline push. */
    if (props_pushed && (ctx->media_want & (1u << XW_MEDIA_TIMELINE)))
      ctx->media_seen[XW_MEDIA_TIMELINE] = 0;

    if ((ctx->media_want & (1u << XW_MEDIA_TIMELINE)) &&
        m->v_timeline > ctx->media_seen[XW_MEDIA_TIMELINE] &&
        xw_we_media_format_timeline(m, small, sizeof(small)) == 0)
      (void)web_media_send(ctx, "Timeline", small,
                           &ctx->media_seen[XW_MEDIA_TIMELINE],
                           m->v_timeline);

    if ((ctx->media_want & (1u << XW_MEDIA_STATUS)) &&
        m->v_status > ctx->media_seen[XW_MEDIA_STATUS] &&
        xw_we_media_format_status(m, small, sizeof(small)) == 0)
      (void)web_media_send(ctx, "Status", small,
                           &ctx->media_seen[XW_MEDIA_STATUS], m->v_status);
  }
}

void xw_web_media_tick(void) {
  if (!xw_web_media_want()) {
    xw_we_media_stop();
    return;
  }
  (void)xw_we_media_start();
  xw_we_media_tick();
  xw_web_media_push(xw_we_media_get());
}

static void web_osd(WebCtx *ctx, const char *name, const char *value, int cur) {
  char msg[XW_OSD_MAX];
  char esc[XW_OSD_MAX * 2];
  char js[768];
  size_t j = 0;
  if (!ctx || !ctx->view)
    return;
  if (xw_osd_format(name, value, cur, msg, sizeof(msg)) != 0)
    return;
  for (size_t i = 0; msg[i] && j + 2 < sizeof(esc); i++) {
    if (msg[i] == '\'' || msg[i] == '\\')
      esc[j++] = '\\';
    esc[j++] = msg[i];
  }
  esc[j] = '\0';
  snprintf(js, sizeof(js),
           "(function(){try{var t='%s';" "var d=document.getElementById('__xwOSD');"
           "if(!d){if(!document.body)return;d=document.createElement('div');"
           "d.id='__xwOSD';"
           "d.style.cssText='position:fixed;right:16px;bottom:48px;padding:8px 12px;'"
           "+'background:rgba(0,0,0,0.65);color:#fff;font:20px sans-serif;'"
           "+'border-radius:4px;z-index:2147483647;pointer-events:none;'"
           "+'transition:opacity 0.3s;';document.body.appendChild(d);}"
           "d.textContent=t;d.style.opacity='1';"
           "clearTimeout(window.__xwOsdT);"
           "window.__xwOsdT=setTimeout(function(){d.style.opacity='0';},%d);}"
           "catch(e){}})();",
           esc, XW_OSD_MS);
  web_eval(ctx, js);
}


/* The view-level mute is a second, independent kill switch: while it is
 * on, no page-side volume (and no JS shim) can produce sound. It must
 * therefore always follow the daemon's own state instead of being set once
 * on a DPMS pause — otherwise `mute off` on a resumed page fixes the shim
 * but leaves the view muted, and sound only returns with a fresh view
 * (i.e. after switching wallpapers). */
static void web_sync_view_mute(WebCtx *ctx) {
  int want;
  if (!ctx || !ctx->view)
    return;
  want = ctx->auto_paused || ctx->ctl_quiet ||
         (ctx->ctl_started && ctx->ctl_muted);
  webkit_web_view_set_is_muted(WEBKIT_WEB_VIEW(ctx->view),
                               want ? TRUE : FALSE);
}

/* Push the daemon's stored level into the page (after a control change, and
 * again after every navigation). */
static void web_push_audio_ctl(WebCtx *ctx) {
  char js[192];
  if (!ctx || !ctx->view)
    return;
  if (ctx->ctl_started) {
    snprintf(js, sizeof(js),
             "window.__xwCtlApply&&window.__xwCtlApply(%g,%d);",
             ctx->ctl_volume / 100.0, ctx->ctl_muted ? 1 : 0);
    web_eval(ctx, js);
    if (ctx->ctl_paused)
      web_eval(ctx, "window.__xwCtlMedia&&window.__xwCtlMedia('pause');");
  }
  web_sync_view_mute(ctx);
  if (ctx->auto_paused)
    web_eval(ctx,
             "window.__xwCtlFreeze&&window.__xwCtlFreeze(true);"
             "window.__xwCtlMedia&&window.__xwCtlMedia('pause');");
}

/* Wallpaper Engine user properties: <root>/project.json general.properties
 * parsed once per wallpaper (dir mode only). Overrides from --set-property
 * shadow the parsed values for list and are replayed after every load. */

static void web_free_parsed(WebCtx *ctx) {
  if (!ctx)
    return;
  free(ctx->props);
  ctx->props = NULL;
  ctx->n_props = 0;
  free(ctx->prop_json);
  ctx->prop_json = NULL;
  ctx->prop_json_len = 0;
}

/* Overrides carry only a value; re-derive the combo label from the cached
 * project.json after every set/replay. */
static void web_combo_text(WebCtx *ctx, XWWebProp *p) {
  char locale[32];
  if (!ctx || !p || strcmp(p->type, "combo") != 0)
    return;
  p->text[0] = '\0';
  if (!ctx->prop_json || ctx->prop_json_len == 0)
    return;
  xw_web_props_locale(locale, sizeof(locale));
  (void)xw_web_props_combo_text(ctx->prop_json, ctx->prop_json_len, locale,
                                p->name, p->value, p->text,
                                sizeof(p->text));
}

/* Drop every runtime override (wallpaper switch: old values must not leak
 * into the new wallpaper even when a property name collides). */
static void web_clear_overrides(WebCtx *ctx) {
  if (!ctx)
    return;
  free(ctx->over);
  ctx->over = NULL;
  ctx->n_over = 0;
}

static void web_prune_overrides(WebCtx *ctx);

/* Per-wallpaper override cache (daemon lifetime, memory only): switching
 * A -> B -> A restores A's customization instead of resetting to
 * project.json defaults, while A/B never see each other's values.
 * Key is the resolved root_dir (dir mode, absolute) else the input path. */
#define XW_WEB_CACHE_MAX 32

typedef struct {
  char key[2048];
  XWWebProp *over;
  int n_over;
} XWWebCacheEnt;

static XWWebCacheEnt *g_cache = NULL;
static int g_ncache = 0;

static void web_cache_key(const char *root_dir, const char *path, char *out,
                          size_t n) {
  if (!out || n == 0)
    return;
  if (root_dir && root_dir[0])
    snprintf(out, n, "%s", root_dir);
  else if (path && path[0])
    snprintf(out, n, "%s", path);
  else
    out[0] = '\0';
}

static XWWebCacheEnt *web_cache_find(const char *key) {
  int i;
  if (!key || !key[0])
    return NULL;
  for (i = 0; i < g_ncache; i++) {
    if (strcmp(g_cache[i].key, key) == 0)
      return &g_cache[i];
  }
  return NULL;
}

static void web_cache_save(const char *key, const XWWebProp *over,
                           int n_over) {
  XWWebCacheEnt *e;
  if (!key || !key[0])
    return;
  e = web_cache_find(key);
  if (e) {
    free(e->over);
    e->over = NULL;
    e->n_over = 0;
    if (n_over <= 0) {
      int idx = (int)(e - g_cache);
      memmove(&g_cache[idx], &g_cache[idx + 1],
              sizeof(*g_cache) * (size_t)(g_ncache - idx - 1));
      g_ncache--;
      if (g_ncache == 0) {
        free(g_cache);
        g_cache = NULL;
      }
      return;
    }
    e->over = malloc(sizeof(*e->over) * (size_t)n_over);
    if (!e->over)
      return;
    memcpy(e->over, over, sizeof(*e->over) * (size_t)n_over);
    e->n_over = n_over;
    return;
  }
  if (n_over <= 0 || !over)
    return;
  if (g_ncache >= XW_WEB_CACHE_MAX) {
    free(g_cache[0].over);
    memmove(&g_cache[0], &g_cache[1],
            sizeof(*g_cache) * (size_t)(g_ncache - 1));
    g_ncache--;
  }
  {
    XWWebCacheEnt *grown =
        realloc(g_cache, sizeof(*grown) * (size_t)(g_ncache + 1));
    if (!grown)
      return;
    g_cache = grown;
    e = &g_cache[g_ncache++];
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->over = malloc(sizeof(*e->over) * (size_t)n_over);
    if (!e->over) {
      g_ncache--;
      return;
    }
    memcpy(e->over, over, sizeof(*e->over) * (size_t)n_over);
    e->n_over = n_over;
  }
}

/* Copy the cached overrides for key into ctx (replacing any live ones),
 * then prune entries whose property vanished from the freshly parsed
 * project.json. No entry -> ctx keeps whatever the caller left it with. */
static void web_cache_restore(WebCtx *ctx, const char *key) {
  XWWebCacheEnt *e;
  if (!ctx || !key || !key[0])
    return;
  e = web_cache_find(key);
  if (!e || e->n_over <= 0 || !e->over)
    return;
  free(ctx->over);
  ctx->over = NULL;
  ctx->n_over = 0;
  ctx->over = malloc(sizeof(*ctx->over) * (size_t)e->n_over);
  if (!ctx->over)
    return;
  memcpy(ctx->over, e->over, sizeof(*ctx->over) * (size_t)e->n_over);
  ctx->n_over = e->n_over;
  web_prune_overrides(ctx);
  if (ctx->n_over == 0) {
    free(ctx->over);
    ctx->over = NULL;
  }
}

/* Test hook: drop the whole per-wallpaper cache so integration cases start
 * from project.json defaults instead of a previous case's overrides. */
void xw_web_cache_clear_for_tests(void) {
  int i;
  for (i = 0; i < g_ncache; i++)
    free(g_cache[i].over);
  free(g_cache);
  g_cache = NULL;
  g_ncache = 0;
}

/* Disk write-through: mirror live overrides to the per-wallpaper sidecar.
 * n_over==0 deletes the sidecar (back to defaults). */
static void web_copy_field(char *dst, size_t dn, const char *src, size_t sn) {
  size_t n = dn < sn ? dn : sn;
  if (n == 0)
    return;
  memcpy(dst, src, n);
  dst[n - 1] = '\0';
}

static void web_disk_save(WebCtx *ctx, const char *key) {
  XWStoredProp *s = NULL;
  int i;
  if (!ctx || !key || !key[0] || !ctx->root_dir[0])
    return;
  if (ctx->n_over <= 0 || !ctx->over) {
    xw_props_store_save(key, NULL, 0);
    return;
  }
  s = malloc(sizeof(*s) * (size_t)ctx->n_over);
  if (!s)
    return;
  for (i = 0; i < ctx->n_over; i++) {
    web_copy_field(s[i].name, sizeof(s[i].name),
                   ctx->over[i].name, sizeof(ctx->over[i].name));
    web_copy_field(s[i].type, sizeof(s[i].type),
                   ctx->over[i].type, sizeof(ctx->over[i].type));
    web_copy_field(s[i].value, sizeof(s[i].value),
                   ctx->over[i].value, sizeof(ctx->over[i].value));
  }
  xw_props_store_save(key, s, ctx->n_over);
  free(s);
}

/* Disk restore: load sidecar into live overrides (replacing them), then
 * prune against freshly parsed project.json. Missing/corrupt file is a
 * no-op (caller keeps memory state). */
static void web_disk_load(WebCtx *ctx, const char *key) {
  XWStoredProp *s = NULL;
  int n = 0, i;
  if (!ctx || !key || !key[0] || !ctx->root_dir[0])
    return;
  if (xw_props_store_load(key, &s, &n) != 0 || n <= 0) {
    free(s);
    return;
  }
  free(ctx->over);
  ctx->over = NULL;
  ctx->n_over = 0;
  ctx->over = malloc(sizeof(*ctx->over) * (size_t)n);
  if (!ctx->over) {
    free(s);
    return;
  }
  for (i = 0; i < n; i++) {
    memset(&ctx->over[i], 0, sizeof(ctx->over[i]));
    web_copy_field(ctx->over[i].name, sizeof(ctx->over[i].name),
                   s[i].name, sizeof(s[i].name));
    web_copy_field(ctx->over[i].type, sizeof(ctx->over[i].type),
                   s[i].type, sizeof(s[i].type));
    web_copy_field(ctx->over[i].value, sizeof(ctx->over[i].value),
                   s[i].value, sizeof(s[i].value));
  }
  free(s);
  ctx->n_over = n;
  web_prune_overrides(ctx);
  if (ctx->n_over == 0) {
    free(ctx->over);
    ctx->over = NULL;
  } else {
    web_cache_save(key, ctx->over, ctx->n_over);
  }
}

static void web_free_props(WebCtx *ctx) {
  if (!ctx)
    return;
  web_free_parsed(ctx);
  web_clear_overrides(ctx);
}

static void web_load_props(WebCtx *ctx) {
  char path[2048];
  FILE *f;
  long sz;
  char *buf;
  size_t nr;
  XWWebProp *tmp = NULL;
  char locale[32];
  int n;

  if (!ctx)
    return;
  /* Re-read the defaults from disk but keep runtime overrides; the caller
   * (web_reload) drops/prunes them on a wallpaper switch. */
  web_free_parsed(ctx);
  if (!ctx->root_dir[0])
    return;
  snprintf(path, sizeof(path), "%s/project.json", ctx->root_dir);
  f = fopen(path, "rb");
  if (!f)
    return;
  fseek(f, 0, SEEK_END);
  sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > (1 << 20)) {
    fclose(f);
    return;
  }
  buf = malloc((size_t)sz);
  if (!buf) {
    fclose(f);
    return;
  }
  nr = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  if (nr != (size_t)sz) {
    free(buf);
    return;
  }
  xw_web_props_locale(locale, sizeof(locale));
  n = xw_web_props_parse(buf, nr, locale, &tmp);
  if (n < 0) {
    fprintf(stderr,
            "xwallpaperd: %s: unreadable properties (malformed or > %d)\n",
            path, XW_WEB_PROPS_MAX);
    free(buf);
    free(tmp);
    return;
  }
  if (n == 0) {
    free(buf);
    free(tmp);
    return;
  }
  ctx->props = tmp;
  ctx->n_props = n;
  ctx->prop_json = buf; /* kept for combo label lookups on overrides */
  ctx->prop_json_len = nr;
}

static XWWebProp *web_find_prop(XWWebProp *arr, int n, const char *name) {
  int i;
  for (i = 0; i < n; i++)
    if (strcmp(arr[i].name, name) == 0)
      return &arr[i];
  return NULL;
}

/* Drop overrides with no matching parsed property (project.json edited, or
 * the same wallpaper re-read with fewer properties). */
static void web_prune_overrides(WebCtx *ctx) {
  int i;
  if (!ctx || !ctx->over || ctx->n_over <= 0)
    return;
  for (i = 0; i < ctx->n_over;) {
    if (web_find_prop(ctx->props, ctx->n_props, ctx->over[i].name))
      i++;
    else {
      ctx->over[i] = ctx->over[ctx->n_over - 1];
      ctx->n_over--;
    }
  }
  if (ctx->n_over == 0) {
    free(ctx->over);
    ctx->over = NULL;
  }
}

/* WE "file" properties carry local paths: relative defaults, absolute
 * user picks, or file:// URLs. An http-origin page cannot touch file:// or
 * absolute-path values at all, so rewrite those to alias URLs on this
 * wallpaper's localhost server before delivery. Relative and http(s) values
 * pass through: they resolve against the document URL and already work.
 * Storage keeps the user's original value; only the delivered copy changes. */
static int web_file_path(const char *v, char *out, size_t n) {
  if (!v || !v[0] || !out || n == 0)
    return -1;
  if (strncmp(v, "file://", 7) == 0) {
    char *p = g_filename_from_uri(v, NULL, NULL);
    if (!p)
      return -1;
    snprintf(out, n, "%s", p);
    g_free(p);
    return 0;
  }
  if (v[0] == '/') {
    if (snprintf(out, n, "%s", v) >= (int)n)
      return -1;
    return 0;
  }
  return -1;
}

static void web_translate_props(WebCtx *ctx, const XWWebProp *in, int n,
                                XWWebProp *out) {
  int i, port;
  if (!ctx || !in || !out || n <= 0)
    return;
  port = ctx->http ? xw_web_http_port(ctx->http) : -1;
  for (i = 0; i < n; i++) {
    char path[4096], url[128];
    int id;
    out[i] = in[i];
    if (strcmp(in[i].type, "file") != 0 || port <= 0)
      continue;
    /* project.json is untrusted workshop content: an absolute/file://
     * default is never aliased. Only --set-property overrides (translated
     * in a separate call) may expose a file outside the wallpaper root. */
    if (in == ctx->props && xw_web_props_value_external(in[i].value))
      continue;
    if (web_file_path(in[i].value, path, sizeof(path)) != 0)
      continue;
    id = xw_web_http_alias(ctx->http, path);
    if (id < 0)
      continue;
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/_xw/file/%d", port, id);
    snprintf(out[i].value, sizeof(out[i].value), "%s", url);
  }
}

static int web_list_props(XWBackend *b, char *out, size_t n, int labels) {
  WebCtx *ctx = (b && b->priv) ? (WebCtx *)b->priv : NULL;
  size_t off = 0;
  int i, count = 0;

  if (!ctx || !out || n == 0 || ctx->n_props <= 0)
    return -1;
  for (i = 0; i < ctx->n_props; i++) {
    const XWWebProp *base = &ctx->props[i];
    const XWWebProp *p = base;
    const XWWebProp *o = web_find_prop(ctx->over, ctx->n_over, p->name);
    int w;
    if (o)
      p = o;
    if (!p->type[0])
      continue;
    if (strchr(p->name, '\t') || strchr(p->name, '\n') ||
        strchr(p->value, '\n'))
      continue;
    if (labels)
      w = snprintf(out + off, n - off, "%s\t%s\t%s\t%s\n", p->name, p->type,
                   p->value, base->label);
    else
      w = snprintf(out + off, n - off, "%s\t%s\t%s\n", p->name, p->type,
                   p->value);
    if (w < 0 || (size_t)w >= n - off)
      return -1;
    off += (size_t)w;
    count++;
  }
  return count;
}

static int web_set_prop(XWBackend *b, const char *name, const char *value,
                        XWError *err) {
  WebCtx *ctx = (b && b->priv) ? (WebCtx *)b->priv : NULL;
  const XWWebProp *known;
  XWWebProp *slot = NULL;
  char js[XW_WEB_PROP_JS_MAX + 128];
  char norm[XW_WEB_PROP_VALUE_MAX];

  if (!ctx || !name || !name[0] || !value) {
    XW_ERROR_SET(err, 1, "invalid args");
    return -1;
  }
  known = web_find_prop(ctx->props, ctx->n_props, name);
  if (!known) {
    XW_ERROR_SET(err, 1, "unknown property '%.64s'", name);
    return -1;
  }
  /* color props also take #rrggbb/#rgb; garbage fails here instead of
   * being silently ignored by the page. */
  if (xw_web_props_normalize(known->type, value, norm, sizeof(norm)) != 0) {
    XW_ERROR_SET(err, 1, "invalid value for '%.64s'", name);
    return -1;
  }
  value = norm;
  slot = web_find_prop(ctx->over, ctx->n_over, name);
  if (!slot) {
    XWWebProp *grown;
    grown = realloc(ctx->over, sizeof(*grown) * (size_t)(ctx->n_over + 1));
    if (!grown) {
      XW_ERROR_SET(err, 1, "out of memory");
      return -1;
    }
    ctx->over = grown;
    slot = &ctx->over[ctx->n_over++];
    memset(slot, 0, sizeof(*slot));
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    snprintf(slot->type, sizeof(slot->type), "%s", known->type);
    snprintf(slot->label, sizeof(slot->label), "%s", known->label);
  }
  snprintf(slot->value, sizeof(slot->value), "%s", value);
  web_combo_text(ctx, slot);
  /* Best effort: a page that has not finished loading (or navigated away)
   * misses this push, but the cached override is replayed on LOAD_FINISHED. */
  {
    XWWebProp one = *slot;
    web_translate_props(ctx, slot, 1, &one);
    if (xw_web_props_apply_js(&one, 1, js, sizeof(js)) == 0)
      web_eval(ctx, js);
  }
  if (strcmp(known->type, "directory") == 0)
    web_dir_refresh(ctx, name);
  {
    char key[2048];
    web_cache_key(ctx->root_dir, ctx->path, key, sizeof(key));
    web_cache_save(key, ctx->over, ctx->n_over);
    web_disk_save(ctx, key);
  }
  return 0;
}

static int web_clear_props(XWBackend *b, XWError *err) {
  WebCtx *ctx = (b && b->priv) ? (WebCtx *)b->priv : NULL;
  char key[2048];
  if (!ctx) {
    XW_ERROR_SET(err, 1, "invalid args");
    return -1;
  }
  if (ctx->n_props <= 0) {
    XW_ERROR_SET(err, 1, "that wallpaper has no user properties");
    return -1;
  }
  web_cache_key(ctx->root_dir, ctx->path, key, sizeof(key));
  web_clear_overrides(ctx);
  web_cache_save(key, NULL, 0);
  web_disk_save(ctx, key);
  /* Re-apply project.json defaults to the live page (best effort). */
  if (ctx->n_props > 0) {
    XWWebProp *tmp = malloc(sizeof(*tmp) * (size_t)ctx->n_props);
    if (tmp) {
      size_t need;
      char *js;
      web_translate_props(ctx, ctx->props, ctx->n_props, tmp);
      need = xw_web_props_object_js_len(tmp, ctx->n_props);
      js = need ? malloc(need + 128) : NULL;
      if (js && xw_web_props_apply_js(tmp, ctx->n_props, js,
                                      need + 128) == 0)
        web_eval(ctx, js);
      free(js);
      free(tmp);
    }
  }
  web_dir_refresh_all(ctx);
  return 0;
}

static int web_control(XWBackend *b, const char *name, const char *value,
                       XWError *err) {
  WebCtx *ctx = (b && b->priv) ? (WebCtx *)b->priv : NULL;
  char js[192];
  if (!ctx || !ctx->view || !name) {
    XW_ERROR_SET(err, 1, "web: not running");
    return -1;
  }
  if (strcmp(name, "volume") == 0) {
    int v = 0;
    if (xw_audio_apply((int)(ctx->ctl_volume + 0.5), value, &v) != 0) {
      XW_ERROR_SET(err, 1, XW_VOLUME_HINT);
      return -1;
    }
    ctx->ctl_volume = v;
    ctx->ctl_muted = 0;
    ctx->ctl_started = 1;
    web_push_audio_ctl(ctx);
    web_osd(ctx, "volume", value, v);
    return 0;
  }
  /* Transient lock-screen mute: keep playback (and its timeline) running,
   * only silence the view. Not persisted, so `mute on/off` in a lock script
   * cannot clobber the user's saved mute state. */
  if (strcmp(name, "quiet") == 0) {
    int want;
    if (xw_ctl_toggle(ctx->ctl_quiet, value, &want) != 0) {
      XW_ERROR_SET(err, 1, "%s takes on, off or toggle", name);
      return -1;
    }
    ctx->ctl_quiet = want;
    web_sync_view_mute(ctx);
    return 0;
  }
  if (strcmp(name, "mute") == 0 || strcmp(name, "pause") == 0) {
    int *flag = strcmp(name, "mute") == 0 ? &ctx->ctl_muted : &ctx->ctl_paused;
    int want;
    if (xw_ctl_toggle(*flag, value, &want) != 0) {
      XW_ERROR_SET(err, 1, "%s takes on, off or toggle", name);
      return -1;
    }
    *flag = want;
    if (strcmp(name, "mute") == 0) {
      ctx->ctl_started = 1;
      web_push_audio_ctl(ctx);
    } else if (!ctx->auto_paused) {
      /* auto-paused pages stay paused regardless; a play here only clears
       * the user flag and is replayed on resume. */
      snprintf(js, sizeof(js),
               "window.__xwCtlMedia&&window.__xwCtlMedia('%s');",
               want ? "pause" : "play");
      web_eval(ctx, js);
    }
    if (strcmp(name, "pause") == 0)
      web_notify_listener_state(ctx);
    web_osd(ctx, name, value, want);
    return 0;
  }
  if (strcmp(name, "seek") == 0) {
    if (!value || !value[0]) {
      XW_ERROR_SET(err, 1, "seek needs seconds");
      return -1;
    }
    snprintf(js, sizeof(js),
             "window.__xwCtlMedia&&window.__xwCtlMedia('seek',%g);",
             atof(value));
    web_eval(ctx, js);
    web_osd(ctx, "seek", value, 0);
    return 0;
  }
  if (strcmp(name, "reload") == 0) {
    webkit_web_view_reload(WEBKIT_WEB_VIEW(ctx->view));
    web_osd(ctx, "reload", NULL, 0);
    return 0;
  }
  XW_ERROR_SET(err, 1, "web does not support '%s'", name);
  return -1;
}

static int web_get_ctl(XWBackend *b, const char *name, char *out, size_t n) {
  WebCtx *ctx = (b && b->priv) ? (WebCtx *)b->priv : NULL;
  if (!ctx || !name || !out || n == 0)
    return -1;
  if (strcmp(name, "volume") == 0)
    return snprintf(out, n, "%d", (int)(ctx->ctl_volume + 0.5)) < (int)n ? 0
                                                                         : -1;
  if (strcmp(name, "mute") == 0)
    return snprintf(out, n, "%d", ctx->ctl_muted ? 1 : 0) < (int)n ? 0 : -1;
  return -1;
}

static void web_audio_message_cb(WebKitUserContentManager *ucm,
                                 JSCValue *value, gpointer ud) {
  (void)ucm;
  (void)value;
  WebCtx *ctx = (WebCtx *)ud;
  if (ctx)
    ctx->want_audio = 1;
  if (ctx)
    ctx->has_audio = 0;
}

static void web_media_message_cb(WebKitUserContentManager *ucm,
                                 JSCValue *value, gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  char *kind = value ? jsc_value_to_string(value) : NULL;
  int idx = -1;
  (void)ucm;
  if (!ctx || !kind) {
    g_free(kind);
    return;
  }
  if (strcmp(kind, "props") == 0)
    idx = XW_MEDIA_PROPS;
  else if (strcmp(kind, "thumb") == 0)
    idx = XW_MEDIA_THUMB;
  else if (strcmp(kind, "playback") == 0)
    idx = XW_MEDIA_PLAYBACK;
  else if (strcmp(kind, "timeline") == 0)
    idx = XW_MEDIA_TIMELINE;
  else if (strcmp(kind, "status") == 0)
    idx = XW_MEDIA_STATUS;
  if (idx >= 0) {
    ctx->media_want |= 1u << idx;
    ctx->media_seen[idx] = 0;
  }
  g_free(kind);
}

/* The effective value of a user property: --set-property overrides win over
 * project.json defaults, exactly like list/set do. */
static const XWWebProp *web_prop_effective(WebCtx *ctx, const char *name) {
  XWWebProp *p;
  if (!ctx || !name || !name[0])
    return NULL;
  p = web_find_prop(ctx->over, ctx->n_over, (char *)name);
  if (!p)
    p = web_find_prop(ctx->props, ctx->n_props, (char *)name);
  return p;
}

/* Directory property values are file:// URIs, absolute paths, or paths
 * relative to the wallpaper root. A project.json default is untrusted
 * workshop content: it may only name a directory under the wallpaper root.
 * An explicit --set-property override may point anywhere. The page never
 * supplies a path, only the property name. */
static int web_dir_value_path(WebCtx *ctx, const char *value,
                              int allow_external, char *out, size_t n) {
  char tmp[2048];
  if (!ctx || !value || !value[0] || !out || n == 0)
    return -1;
  if (strncmp(value, "file://", 7) == 0) {
    char *p = g_filename_from_uri(value, NULL, NULL);
    if (!p)
      return -1;
    snprintf(tmp, sizeof(tmp), "%s", p);
    g_free(p);
    return xw_web_dir_value_resolve(ctx->root_dir, tmp, allow_external, out,
                                    n);
  }
  return xw_web_dir_value_resolve(ctx->root_dir, value, allow_external, out,
                                  n);
}

static void web_dir_state_free(WebCtx *ctx) {
  int i, j;
  if (!ctx)
    return;
  for (i = 0; i < ctx->n_dir_state; i++) {
    for (j = 0; j < ctx->dir_state[i].n; j++) {
      free(ctx->dir_state[i].files[j]);
      if (ctx->dir_state[i].urls)
        free(ctx->dir_state[i].urls[j]);
    }
    free(ctx->dir_state[i].files);
    free(ctx->dir_state[i].urls);
  }
  free(ctx->dir_state);
  ctx->dir_state = NULL;
  ctx->n_dir_state = 0;
}

static XWWebDirState *web_dir_state_get(WebCtx *ctx, const char *name) {
  XWWebDirState *grown;
  int i;
  for (i = 0; i < ctx->n_dir_state; i++)
    if (strcmp(ctx->dir_state[i].name, name) == 0)
      return &ctx->dir_state[i];
  grown = realloc(ctx->dir_state,
                  sizeof(*grown) * (size_t)(ctx->n_dir_state + 1));
  if (!grown)
    return NULL;
  ctx->dir_state = grown;
  memset(&grown[ctx->n_dir_state], 0, sizeof(grown[0]));
  snprintf(grown[ctx->n_dir_state].name,
           sizeof(grown[ctx->n_dir_state].name), "%s", name);
  return &grown[ctx->n_dir_state++];
}

static int web_dir_index(char *const *arr, int n, const char *path) {
  int i;
  if (!arr || !path)
    return -1;
  for (i = 0; i < n; i++)
    if (arr[i] && strcmp(arr[i], path) == 0)
      return i;
  return -1;
}

static int web_dir_url(WebCtx *ctx, int mid, const char *dir, const char *path,
                       char *out, size_t n) {
  const char *rel = path;
  char *esc;
  int port = ctx->http ? xw_web_http_port(ctx->http) : -1;
  size_t dl = strlen(dir);
  if (port <= 0 || mid < 0 || !path)
    return -1;
  if (strncmp(rel, dir, dl) == 0)
    rel += dl;
  while (*rel == '/')
    rel++;
  esc = g_uri_escape_string(rel, "/", FALSE);
  if (!esc)
    return -1;
  if (snprintf(out, n, "http://127.0.0.1:%d/_xw/dir/%d/%s", port, mid, esc) >=
      (int)n) {
    g_free(esc);
    return -1;
  }
  g_free(esc);
  return 0;
}

/* Resolve, mount and scan one directory property. Returns the file count
 * (0 for no http server, bad value or an empty directory); files is NULL in
 * that case. Shared by fetchall events and ondemand random requests. */
static int web_dir_collect(WebCtx *ctx, const XWWebProp *base,
                           const XWWebProp *val, char *dir, size_t dn,
                           int *mid, char ***files) {
  int n, explicit;
  *files = NULL;
  *mid = -1;
  if (!ctx || !base || !val || !ctx->http)
    return 0;
  explicit = web_find_prop(ctx->over, ctx->n_over, base->name) != NULL;
  if (web_dir_value_path(ctx, val->value, explicit, dir, dn) != 0) {
    if (!explicit && xw_web_props_value_external(val->value))
      fprintf(stderr,
              "xwallpaperd: %s: ignoring external path from project.json; "
              "set it explicitly with --set-property to allow\n",
              base->name);
    return 0;
  }
  *mid = xw_web_http_mount_dir(ctx->http, dir);
  if (*mid < 0)
    return 0;
  n = xw_web_dir_scan(dir, base->file_type, files,
                      XW_WEB_DIR_SCAN_DEFAULT_MAX);
  return n > 0 ? n : 0;
}

/* URLs aligned with files; entries stay NULL when a URL cannot be built. */
static char **web_dir_urls_for(WebCtx *ctx, int mid, const char *dir,
                               char *const *files, int n) {
  char **urls;
  int i;
  if (n <= 0)
    return NULL;
  urls = calloc((size_t)n, sizeof(*urls));
  for (i = 0; urls && i < n; i++) {
    char one[4096];
    if (web_dir_url(ctx, mid, dir, files[i], one, sizeof(one)) == 0)
      urls[i] = strdup(one);
  }
  return urls;
}

/* Deliver one WE directory event. The page may define the listener after
 * LOAD_FINISHED, so retry briefly rather than dropping the list. */
static void web_dir_emit(WebCtx *ctx, const char *cb, const char *name,
                         char *const *urls, int n) {
  GString *arr;
  char *esc_name, *js, *esc;
  int i;
  if (!ctx || !ctx->view || ctx->dead || !cb || !name || !urls || n <= 0)
    return;
  arr = g_string_new("[");
  for (i = 0; i < n; i++) {
    if (!urls[i] || !urls[i][0])
      continue;
    esc = g_strescape(urls[i], NULL);
    if (arr->len > 1)
      g_string_append_c(arr, ',');
    g_string_append_printf(arr, "\"%s\"", esc ? esc : "");
    g_free(esc);
  }
  g_string_append_c(arr, ']');
  if (arr->len <= 2) { /* nothing the page can load */
    g_string_free(arr, TRUE);
    return;
  }
  esc_name = g_strescape(name, NULL);
  js = g_strdup_printf(
      "(function(){var n=0;function a(){var L=window.wallpaperPropertyListener;"
      "if(!L||typeof L.%s!=='function'){if(++n<50)setTimeout(a,200);return;}"
      "try{L.%s(\"%s\",%s);}catch(e){}}a();})();",
      cb, cb, esc_name ? esc_name : "", arr->str);
  g_free(esc_name);
  g_string_free(arr, TRUE);
  if (!js)
    return;
  web_eval(ctx, js);
  g_free(js);
}

/* Rescan one fetchall directory property and deliver only the difference
 * against the last delivery. Empty/missing directories remove everything. */
static void web_dir_refresh(WebCtx *ctx, const char *name) {
  const XWWebProp *base, *val;
  XWWebDirState *st;
  char dir[4096];
  char **files = NULL, **urls = NULL;
  char **add = NULL, **rem = NULL;
  char **add_urls = NULL, **rem_urls = NULL;
  int n = 0, mid = -1, na = 0, nr = 0, i;
  if (!ctx || !name)
    return;
  /* Metadata (type/mode/fileType) lives in project.json; overrides only
   * carry a value, so never read those fields from the effective copy. */
  base = web_find_prop(ctx->props, ctx->n_props, (char *)name);
  val = web_prop_effective(ctx, name);
  if (!base || !val || strcmp(base->type, "directory") != 0)
    return;
  if (strcmp(base->mode, "fetchall") != 0)
    return;
  st = web_dir_state_get(ctx, name);
  if (!st)
    return;
  n = web_dir_collect(ctx, base, val, dir, sizeof(dir), &mid, &files);
  urls = web_dir_urls_for(ctx, mid, dir, files, n);
  if (xw_web_dir_diff(st->files, st->n, files, n, &add, &na, &rem, &nr) == 0) {
    if (nr > 0) {
      rem_urls = calloc((size_t)nr, sizeof(*rem_urls));
      for (i = 0; rem_urls && i < nr; i++) {
        int idx = web_dir_index(st->files, st->n, rem[i]);
        if (idx >= 0 && st->urls && st->urls[idx])
          rem_urls[i] = strdup(st->urls[idx]);
      }
      web_dir_emit(ctx, "userDirectoryFilesRemoved", name, rem_urls, nr);
    }
    if (na > 0) {
      add_urls = calloc((size_t)na, sizeof(*add_urls));
      for (i = 0; add_urls && i < na; i++) {
        int idx = web_dir_index(files, n, add[i]);
        if (idx >= 0 && urls && urls[idx])
          add_urls[i] = strdup(urls[idx]);
      }
      web_dir_emit(ctx, "userDirectoryFilesAddedOrChanged", name, add_urls,
                   na);
    }
  }
  for (i = 0; i < na; i++)
    free(add[i]);
  free(add);
  for (i = 0; i < nr; i++)
    free(rem[i]);
  free(rem);
  if (rem_urls) {
    for (i = 0; i < nr; i++)
      free(rem_urls[i]);
    free(rem_urls);
  }
  if (add_urls) {
    for (i = 0; i < na; i++)
      free(add_urls[i]);
    free(add_urls);
  }
  for (i = 0; i < st->n; i++) {
    free(st->files[i]);
    if (st->urls)
      free(st->urls[i]);
  }
  free(st->files);
  free(st->urls);
  st->files = files;
  st->urls = urls;
  st->n = n;
}

static void web_dir_refresh_all(WebCtx *ctx) {
  int i;
  if (!ctx)
    return;
  for (i = 0; i < ctx->n_props; i++)
    if (strcmp(ctx->props[i].type, "directory") == 0 &&
        strcmp(ctx->props[i].mode, "fetchall") == 0)
      web_dir_refresh(ctx, ctx->props[i].name);
}

static void web_random_reply(WebCtx *ctx, int id, const char *url) {
  char *esc = g_strescape(url ? url : "", NULL);
  char *js = g_strdup_printf(
      "window.__xwRandomFile&&window.__xwRandomFile(%d,\"%s\");", id,
      esc ? esc : "");
  g_free(esc);
  if (!js)
    return;
  web_eval(ctx, js);
  g_free(js);
}

/* ondemand directory property: page posts "<callback id>\n<property name>";
 * native resolves the directory, picks a random matching file and replies
 * with an http URL (file:// is unreadable from an http-origin page). */
static void web_random_message_cb(WebKitUserContentManager *ucm,
                                  JSCValue *value, gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  char *msg = value ? jsc_value_to_string(value) : NULL;
  char *nl;
  char dir[4096];
  int id = 0, mid = -1, n = 0;
  char **files = NULL;
  (void)ucm;
  if (!ctx || !msg)
    goto out;
  nl = strchr(msg, '\n');
  if (!nl)
    goto out;
  *nl = '\0';
  id = atoi(msg);
  {
    /* Metadata comes from project.json: overrides only carry a value. */
    const XWWebProp *base =
        web_find_prop(ctx->props, ctx->n_props, nl + 1);
    const XWWebProp *val = web_prop_effective(ctx, nl + 1);
    if (!base || !val || strcmp(base->type, "directory") != 0)
      goto out; /* unknown / non-directory properties are ignored */
    if (!ctx->http) {
      web_random_reply(ctx, id, "");
      goto out;
    }
    n = web_dir_collect(ctx, base, val, dir, sizeof(dir), &mid, &files);
  }
  if (n <= 0) {
    web_random_reply(ctx, id, "");
    goto out;
  }
  {
    char url[4096];
    if (web_dir_url(ctx, mid, dir, files[g_random_int_range(0, n)], url,
                    sizeof(url)) == 0)
      web_random_reply(ctx, id, url);
    else
      web_random_reply(ctx, id, "");
  }
out:
  for (int i = 0; i < n; i++)
    free(files[i]);
  free(files);
  g_free(msg);
}

static void web_apply_wallpaper_policy(WebKitWebView *view, WebCtx *ctx) {
  WebKitUserContentManager *ucm =
      webkit_web_view_get_user_content_manager(view);
  if (!ucm)
    return;
  WebKitUserStyleSheet *sheet = webkit_user_style_sheet_new(
      kWallpaperCSS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_STYLE_LEVEL_USER, NULL, NULL);
  if (sheet) {
    webkit_user_content_manager_add_style_sheet(ucm, sheet);
    webkit_user_style_sheet_unref(sheet);
  }
  WebKitUserScript *script = webkit_user_script_new(
      kWallpaperJS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
  if (script) {
    webkit_user_content_manager_add_script(ucm, script);
    webkit_user_script_unref(script);
  }
  WebKitUserScript *audio = webkit_user_script_new(
      kAudioJS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
  if (audio) {
    webkit_user_content_manager_add_script(ucm, audio);
    webkit_user_script_unref(audio);
  }
  WebKitUserScript *ctl = webkit_user_script_new(
      kAudioCtlJS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
  if (ctl) {
    webkit_user_content_manager_add_script(ucm, ctl);
    webkit_user_script_unref(ctl);
  }
  WebKitUserScript *media = webkit_user_script_new(
      kMediaJS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
  if (media) {
    webkit_user_content_manager_add_script(ucm, media);
    webkit_user_script_unref(media);
  }
  WebKitUserScript *stub = webkit_user_script_new(
      kStubJS, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
  if (stub) {
    webkit_user_content_manager_add_script(ucm, stub);
    webkit_user_script_unref(stub);
  }
  g_signal_connect(ucm, "script-message-received::xwAudio",
                   G_CALLBACK(web_audio_message_cb), ctx);
  webkit_user_content_manager_register_script_message_handler(ucm, "xwAudio",
                                                              NULL);
  g_signal_connect(ucm, "script-message-received::xwMedia",
                   G_CALLBACK(web_media_message_cb), ctx);
  webkit_user_content_manager_register_script_message_handler(ucm, "xwMedia",
                                                              NULL);
  g_signal_connect(ucm, "script-message-received::xwRandom",
                   G_CALLBACK(web_random_message_cb), ctx);
  webkit_user_content_manager_register_script_message_handler(ucm, "xwRandom",
                                                              NULL);
}

/* Per-wallpaper data dir: ~/.local/share/xwallpaper/web/<sha256 of root or
 * URL>. Same-wallpaper runs share it; different wallpapers never do. */
static char *web_user_subdir(const WebCtx *ctx, const char *base) {
  const char *key = ctx->root_dir[0] ? ctx->root_dir : ctx->path;
  char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
                                            key ? key : "", -1);
  char *dir = g_build_filename(base, "xwallpaper", "web", sum, NULL);
  g_free(sum);
  return dir;
}

/* <data>/localstorage/http_127.0.0.1_<port>.localstorage[<-suffix>] */
static char *web_origin_db(const char *dir, int port, const char *suffix) {
  char name[96];
  snprintf(name, sizeof(name), "localstorage/http_127.0.0.1_%d.localstorage%s",
           port, suffix ? suffix : "");
  return g_build_filename(dir, name, NULL);
}

static int web_copy_file(const char *src, const char *dst) {
  GFile *s = g_file_new_for_path(src);
  GFile *d;
  char *tmp = g_strdup_printf("%s.tmp.%d", dst, (int)getpid());
  GError *e = NULL;
  int rc = -1;
  d = g_file_new_for_path(tmp);
  if (g_file_copy(s, d, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &e)) {
    chmod(tmp, 0600);
    if (rename(tmp, dst) == 0)
      rc = 0;
  }
  if (rc != 0)
    unlink(tmp);
  if (e)
    g_error_free(e);
  g_object_unref(s);
  g_object_unref(d);
  g_free(tmp);
  return rc;
}

/* WPE WebKit stores localStorage per origin under
 * storage/<hash>/<hash>/LocalStorage/localstorage.sqlite3 where <hash> is
 * base64url(SHA256(origin + salt)) and origin is the serialized origin. */
static gchar *web_storage_hash(const guchar *salt, gsize salt_len, int port) {
  char origin[64];
  snprintf(origin, sizeof(origin), "http://127.0.0.1:%d", port);
  GChecksum *cs = g_checksum_new(G_CHECKSUM_SHA256);
  if (!cs)
    return NULL;
  g_checksum_update(cs, (const guchar *)origin, (gssize)strlen(origin));
  g_checksum_update(cs, salt, (gssize)salt_len);
  guint8 digest[32];
  gsize dlen = sizeof(digest);
  g_checksum_get_digest(cs, digest, &dlen);
  g_checksum_free(cs);
  gchar *b64 = g_base64_encode(digest, dlen);
  if (!b64)
    return NULL;
  for (char *p = b64; *p; p++) {
    if (*p == '+')
      *p = '-';
    else if (*p == '/')
      *p = '_';
  }
  size_t n = strlen(b64);
  while (n > 0 && b64[n - 1] == '=')
    b64[--n] = '\0';
  return b64;
}

static int web_origin_block_port(const guint8 *data, gsize len, int *port) {
  if (!data || len < 26 || !port)
    return -1;
  /* scheme="http", host="127.0.0.1", port type 1 + uint16 little-endian */
  if (data[4] != 1 || memcmp(data + 5, "http", 4) != 0 ||
      data[13] != 1 || memcmp(data + 14, "127.0.0.1", 9) != 0 ||
      data[23] != 1)
    return -1;
  int p = data[24] | (data[25] << 8);
  if (p < 1)
    return -1;
  *port = p;
  return 0;
}

static int web_parse_origin_port(const guint8 *data, gsize len, int *port) {
  return web_origin_block_port(data, len, port);
}

static int web_copy_storage_dir(const char *src, const char *dst) {
  if (g_mkdir_with_parents(dst, 0700) != 0)
    return -1;
  GDir *d = g_dir_open(src, 0, NULL);
  if (!d)
    return -1;
  int copied = 0;
  const char *name;
  while ((name = g_dir_read_name(d))) {
    if (g_str_has_suffix(name, "-shm"))
      continue;
    char *s = g_build_filename(src, name, NULL);
    char *t = g_build_filename(dst, name, NULL);
    if (g_file_test(s, G_FILE_TEST_IS_REGULAR) && web_copy_file(s, t) == 0)
      copied++;
    g_free(s);
    g_free(t);
  }
  g_dir_close(d);
  return copied > 0 ? 0 : -1;
}

static int web_write_origin_patched(const char *src, const char *dst, int from,
                                    int to) {
  gchar *data = NULL;
  gsize len = 0;
  if (!g_file_get_contents(src, &data, &len, NULL))
    return -1;
  if (len < 26 || len % 26 != 0) {
    g_free(data);
    return -1;
  }
  for (gsize off = 0; off < len; off += 26) {
    guint8 *block = (guint8 *)data + off;
    int port = 0;
    if (web_origin_block_port(block, 26, &port) != 0 || port != from) {
      g_free(data);
      return -1;
    }
    block[24] = (guint8)(to & 0xff);
    block[25] = (guint8)((to >> 8) & 0xff);
  }
  char *tmp = g_strdup_printf("%s.tmp.%d", dst, (int)getpid());
  int rc = -1;
  if (g_file_set_contents(tmp, data, (gssize)len, NULL)) {
    chmod(tmp, 0600);
    if (rename(tmp, dst) == 0)
      rc = 0;
  }
  if (rc != 0)
    unlink(tmp);
  g_free(tmp);
  g_free(data);
  return rc;
}

static int web_migrate_new_storage(const char *dir, int from, int to) {
  char *salt_path = g_build_filename(dir, "storage", "salt", NULL);
  gchar *salt = NULL;
  gsize salt_len = 0;
  int moved = 0;
  if (!g_file_get_contents(salt_path, &salt, &salt_len, NULL) ||
      salt_len == 0) {
    g_free(salt_path);
    g_free(salt);
    return 0;
  }
  g_free(salt_path);
  gchar *hfrom = web_storage_hash((const guchar *)salt, salt_len, from);
  gchar *hto = web_storage_hash((const guchar *)salt, salt_len, to);
  g_free(salt);
  if (!hfrom || !hto)
    goto out;
  char *old_root = g_build_filename(dir, "storage", hfrom, hfrom, NULL);
  char *new_root = g_build_filename(dir, "storage", hto, hto, NULL);
  char *old_ls = g_build_filename(old_root, "LocalStorage", NULL);
  char *new_ls = g_build_filename(new_root, "LocalStorage", NULL);
  char *new_db = g_build_filename(new_ls, "localstorage.sqlite3", NULL);
  char *old_origin = g_build_filename(old_root, "origin", NULL);
  char *new_origin = g_build_filename(new_root, "origin", NULL);
  if (!g_file_test(new_db, G_FILE_TEST_EXISTS) &&
      g_file_test(old_ls, G_FILE_TEST_IS_DIR) &&
      g_mkdir_with_parents(new_ls, 0700) == 0 &&
      web_write_origin_patched(old_origin, new_origin, from, to) == 0 &&
      web_copy_storage_dir(old_ls, new_ls) == 0)
    moved = 1;
  g_free(old_root);
  g_free(new_root);
  g_free(old_ls);
  g_free(new_ls);
  g_free(new_db);
  g_free(old_origin);
  g_free(new_origin);
out:
  g_free(hfrom);
  g_free(hto);
  return moved;
}

/* Newest flat localStorage origin in this wallpaper's data dir (0 when
 * none). Used when the port sidecar was lost: the page's data is still
 * there under the old origin and should not be abandoned. */
static int web_newest_origin_port(const char *dir, int exclude) {
  GDir *d;
  const char *name;
  char *ldir;
  int best_port = 0;
  gint64 best = 0;
  if (!dir)
    return 0;
  ldir = g_build_filename(dir, "storage", NULL);
  d = g_dir_open(ldir, 0, NULL);
  if (d) {
    while ((name = g_dir_read_name(d)) != NULL) {
      char *op = g_build_filename(ldir, name, name, "origin", NULL);
      gchar *odata = NULL;
      gsize olen = 0;
      int port = 0;
      if (g_file_get_contents(op, &odata, &olen, NULL) &&
          web_parse_origin_port((const guint8 *)odata, olen, &port) == 0 &&
          port > 0 && port != exclude) {
        struct stat st;
        if (stat(op, &st) == 0 && (gint64)st.st_mtime > best) {
          best = (gint64)st.st_mtime;
          best_port = port;
        }
      }
      g_free(odata);
      g_free(op);
    }
    g_dir_close(d);
  }
  g_free(ldir);
  if (best_port > 0)
    return best_port;
  ldir = g_build_filename(dir, "localstorage", NULL);
  d = g_dir_open(ldir, 0, NULL);
  if (!d) {
    g_free(ldir);
    return 0;
  }
  while ((name = g_dir_read_name(d)) != NULL) {
    int port = 0;
    struct stat st;
    char *p;
    if (sscanf(name, "http_127.0.0.1_%d.localstorage", &port) != 1 ||
        port <= 0 || port == exclude)
      continue;
    p = g_build_filename(ldir, name, NULL);
    if (stat(p, &st) == 0) {
      gint64 m = st.st_mtime;
      char *w = g_strdup_printf("%s-wal", p);
      struct stat wst;
      if (stat(w, &wst) == 0 && wst.st_mtime > m)
        m = wst.st_mtime;
      g_free(w);
      if (m > best) {
        best = m;
        best_port = port;
      }
    }
    g_free(p);
  }
  g_dir_close(d);
  g_free(ldir);
  return best_port;
}

/* WebKit keys storage by full origin, so a loopback port change hides all
 * previous page data. When this start could not reuse the saved port, copy
 * the flat localStorage database (and its WAL) to the new origin before the
 * first load. The old file stays put as a backup. Returns 1 when copied. */
static int web_migrate_origin_db(WebCtx *ctx, int from, int to) {
  char *dir, *src, *dst, *wal_src;
  int moved = 0;
  if (!ctx || from <= 0 || to <= 0 || from == to)
    return 0;
  dir = web_user_subdir(ctx, g_get_user_data_dir());
  if (!dir)
    return 0;
  if (web_migrate_new_storage(dir, from, to)) {
    g_free(dir);
    return 1;
  }
  src = web_origin_db(dir, from, NULL);
  dst = web_origin_db(dir, to, NULL);
  /* Existing data on the new origin wins: never clobber it. */
  if (!g_file_test(dst, G_FILE_TEST_EXISTS) &&
      g_file_test(src, G_FILE_TEST_EXISTS) &&
      web_copy_file(src, dst) == 0) {
    char *dst_wal = web_origin_db(dir, to, "-wal");
    char *dst_shm = web_origin_db(dir, to, "-shm");
    /* Uncheckpointed pages live in the WAL; carry it and drop the stale
     * shared-memory file (SQLite rebuilds it for the copied database). */
    unlink(dst_wal);
    unlink(dst_shm);
    wal_src = web_origin_db(dir, from, "-wal");
    if (g_file_test(wal_src, G_FILE_TEST_EXISTS))
      web_copy_file(wal_src, dst_wal);
    g_free(wal_src);
    g_free(dst_wal);
    g_free(dst_shm);
    moved = 1;
  }
  g_free(src);
  g_free(dst);
  g_free(dir);
  return moved;
}

/* Rewrite stored WE alias URLs (http://127.0.0.1:<old>/_xw/file/N) to the
 * origin this run actually bound, before any page script reads them. Chained
 * port moves from older builds may have left more than one old port behind,
 * so normalize every loopback port, not just the last one. */
static void web_add_origin_rewrite(WebCtx *ctx, int from, int to) {
  char *js;
  WebKitUserContentManager *ucm;
  WebKitUserScript *us;
  if (!ctx || !ctx->view || from <= 0 || to <= 0 || from == to)
    return;
  js = g_strdup_printf(
      "(function(){try{var re=/127\\.0\\.0\\.1:\\d+(?![0-9])/g;"
      "for(var i=0;i<localStorage.length;i++){"
      "var k=localStorage.key(i),v=localStorage.getItem(k);"
      "if(typeof v==='string'&&v.indexOf('127.0.0.1:')>=0)"
      "localStorage.setItem(k,v.replace(re,'127.0.0.1:%d'));}"
      "}catch(e){}})();",
      to);
  if (!js)
    return;
  ucm = webkit_web_view_get_user_content_manager(WEBKIT_WEB_VIEW(ctx->view));
  if (ucm) {
    us = webkit_user_script_new(js, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
                                NULL, NULL);
    if (us) {
      webkit_user_content_manager_add_script(ucm, us);
      webkit_user_script_unref(us);
    }
  }
  g_free(js);
  ctx->origin_rewrite_added = 1;
}

/* Per-wallpaper WebsiteDataManager: storage/cookies/cache land under
 * ~/.local/share|cache/xwallpaper/web/<sha256 of wallpaper root or URL>.
 * Same-wallpaper runs share settings (localStorage/IndexedDB survive daemon
 * restarts); different wallpapers never share. */
static WebKitNetworkSession *web_new_network_session(WebCtx *ctx) {
  char *data = web_user_subdir(ctx, g_get_user_data_dir());
  char *cache = web_user_subdir(ctx, g_get_user_cache_dir());
  g_mkdir_with_parents(data, 0700);
  g_mkdir_with_parents(cache, 0700);
  WebKitNetworkSession *session = webkit_network_session_new(data, cache);
  g_free(data);
  g_free(cache);
  return session;
}

/* Wallpaper Engine emulation: WE calls
 * window.wallpaperPropertyListener.applyUserProperties(all properties) on
 * load, and many wallpapers only apply their project.json defaults
 * (background, sizes, colors) inside that callback. Without it such pages
 * render with transparent/missing backgrounds. After load, fetch the
 * sibling project.json (dir mode only) and deliver general.properties,
 * retrying briefly while the page script is still defining the listener.
 * Cached --set-property overrides are applied right after the defaults so
 * they survive reloads and page navigations. */
static void web_deliver_we_properties(WebKitWebView *view, WebCtx *ctx) {
  static const char *kTpl =
      "(function(){"
      "var M=%s;"
      "var tries=0;"
      "function attempt(){"
      "tries++;"
      "var L=window.wallpaperPropertyListener;"
      "if(!L||typeof L.applyUserProperties!=='function'){"
      "if(tries<50)setTimeout(attempt,200);"
      "return;}"
      "fetch('project.json').then(function(r){return r.json();})"
      ".then(function(p){"
      "if(p&&p.general&&p.general.properties){"
      "try{L.applyUserProperties(p.general.properties);}catch(e){}}"
      "if(M){try{L.applyUserProperties(M);}catch(e){}}"
      "}).catch(function(){"
      "if(M){try{L.applyUserProperties(M);}catch(e){}}});"
      "}"
      "attempt();"
      "})();";
  char *merged = NULL;
  char *script;

  /* Merged translated values (defaults overlaid with overrides) so WE
   * file properties pointing outside the root keep working over http. */
  if (ctx && (ctx->n_props > 0 || ctx->n_over > 0)) {
    XWWebProp *tmp =
        malloc(sizeof(*tmp) * (size_t)(ctx->n_props + ctx->n_over));
    if (tmp) {
      int i, m = 0;
      size_t need;
      web_translate_props(ctx, ctx->props, ctx->n_props, tmp);
      m = ctx->n_props;
      for (i = 0; i < ctx->n_over; i++) {
        XWWebProp one;
        int j;
        web_translate_props(ctx, &ctx->over[i], 1, &one);
        for (j = 0; j < m; j++)
          if (strcmp(tmp[j].name, one.name) == 0) {
            tmp[j] = one;
            web_combo_text(ctx, &tmp[j]);
            break;
          }
        if (j == m && m < ctx->n_props + ctx->n_over) {
          tmp[m] = one;
          web_combo_text(ctx, &tmp[m]);
          m++;
        }
      }
      need = xw_web_props_object_js_len(tmp, m);
      merged = need ? malloc(need) : NULL;
      if (merged &&
          xw_web_props_object_js(tmp, m, merged, need) != 0) {
        free(merged);
        merged = NULL;
      }
      free(tmp);
    }
  }
  script = g_strdup_printf(kTpl, merged ? merged : "null");
  free(merged);
  if (!script)
    return;
  webkit_web_view_evaluate_javascript(view, script, -1, NULL, NULL, NULL,
                                       NULL, NULL);
  g_free(script);
}

/* WE general application state: pages read the user's frame limit from
 * applyGeneralProperties and react to pause/resume via setPaused. Both
 * methods are optional, and a page may define the listener after
 * document-start, so retry briefly like the property path. Pause has one
 * source of truth: the user paused OR the system auto-paused (DPMS off or a
 * fullscreen client). */
static void web_notify_listener_state(WebCtx *ctx) {
  char gen[128] = "";
  char js[512];
  if (!ctx || !ctx->view || ctx->dead)
    return;
  if (ctx->fps > 0.0)
    snprintf(gen, sizeof(gen),
             "try{if(L.applyGeneralProperties)"
             "L.applyGeneralProperties({fps:%d});}catch(e){}",
             (int)(ctx->fps + 0.5));
  snprintf(js, sizeof(js),
           "(function(){var n=0;function a(){"
           "var L=window.wallpaperPropertyListener;"
           "if(!L){if(++n<50)setTimeout(a,200);return;}"
           "%s"
           "try{if(L.setPaused)L.setPaused(%s);}catch(e){}"
           "}a();})();",
           gen, (ctx->auto_paused || ctx->ctl_paused) ? "true" : "false");
  web_eval(ctx, js);
}

/* One-shot file:// -> http localStorage migration. The file:// era keyed
 * each wallpaper's storage under "file://"; the http server changed the
 * origin, orphaning it (same data dir, different origin key). Once per
 * wallpaper: load the entry over file://, dump localStorage to native,
 * load over http, write it back, reload once so the page reads it on a
 * normal load, record the marker. File-origin wins wholesale: post-switch
 * http orphans only ever held defaults the page rewrote blind. */
static const char *kMigDumpJS =
    "(function(){try{var o={},n=0;"
    "for(var i=0;i<localStorage.length;i++){"
    "var k=localStorage.key(i);o[k]=localStorage.getItem(k);n++;}"
    "return n?JSON.stringify(o):'';}catch(e){return null;}})()";

static char *web_file_uri(WebCtx *ctx) {
  char full[2048];
  if (!ctx || !ctx->root_dir[0])
    return NULL;
  snprintf(full, sizeof(full), "%s/%s", ctx->root_dir, ctx->entry);
  return g_filename_to_uri(full, NULL, NULL);
}

static char *web_http_uri(WebCtx *ctx) {
  char *esc, *uri;
  if (!ctx || !ctx->http)
    return NULL;
  esc = g_uri_escape_string(ctx->entry, NULL, FALSE);
  if (!esc)
    return NULL;
  uri = g_strdup_printf("http://127.0.0.1:%d/%s",
                        xw_web_http_port(ctx->http), esc);
  g_free(esc);
  return uri;
}

static void web_load_http_uri(WebCtx *ctx) {
  char *uri;
  if (!ctx || !ctx->view)
    return;
  uri = web_http_uri(ctx);
  if (uri) {
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(ctx->view), uri);
    g_free(uri);
  }
}

static void web_mig_key(WebCtx *ctx, char *out, size_t n) {
  if (!ctx || !out || n == 0)
    return;
  web_cache_key(ctx->root_dir, ctx->path, out, n);
}

static void web_mig_dump_done(GObject *o, GAsyncResult *r, gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  GError *e = NULL;
  JSCValue *v = NULL;
  char *s = NULL;
  (void)o;
  if (!ctx || ctx->dead || ctx->migrating != 1)
    return;
  v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(o), r, &e);
  if (v) {
    s = jsc_value_to_string(v);
    g_object_unref(v);
  }
  if (e)
    g_error_free(e);
  if (s && s[0] && strcmp(s, "null") != 0) {
    free(ctx->mig_json);
    ctx->mig_json = strdup(s);
    ctx->migrating = 2;
  } else {
    char key[2048];
    web_mig_key(ctx, key, sizeof(key));
    xw_props_migrated_set(key);
    ctx->migrating = 0;
  }
  g_free(s);
  web_load_http_uri(ctx);
}

static void web_mig_dump(WebKitWebView *view, WebCtx *ctx) {
  if (!view || !ctx)
    return;
  webkit_web_view_evaluate_javascript(view, kMigDumpJS, -1, NULL, NULL, NULL,
                                       web_mig_dump_done, ctx);
}

static void web_mig_restore_done(GObject *o, GAsyncResult *r, gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  GError *e = NULL;
  JSCValue *v = NULL;
  char *s = NULL;
  (void)o;
  if (!ctx || ctx->dead || ctx->migrating != 2)
    return;
  v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(o), r, &e);
  if (v) {
    s = jsc_value_to_string(v);
    g_object_unref(v);
  }
  if (e)
    g_error_free(e);
  if (s && atoi(s) >= 0) {
    char key[2048];
    web_mig_key(ctx, key, sizeof(key));
    xw_props_migrated_set(key);
  }
  g_free(s);
  free(ctx->mig_json);
  ctx->mig_json = NULL;
  /* Reload so the page itself reads the carried storage on a normal load. */
  ctx->migrating = 3;
  if (ctx->view)
    webkit_web_view_reload(WEBKIT_WEB_VIEW(ctx->view));
}

static void web_mig_restore(WebKitWebView *view, WebCtx *ctx) {
  char *js;
  if (!view || !ctx || !ctx->mig_json) {
    if (ctx)
      ctx->migrating = 0;
    return;
  }
  js = g_strdup_printf(
      "(function(){try{var o=(%s);var n=0;"
      "for(var k in o){try{localStorage.setItem(k,o[k]);n++;}catch(x){}}"
      "return n;}catch(e){return -1;}})()",
      ctx->mig_json);
  if (!js) {
    ctx->migrating = 0;
    return;
  }
  webkit_web_view_evaluate_javascript(view, js, -1, NULL, NULL, NULL,
                                       web_mig_restore_done, ctx);
  g_free(js);
}

static void web_mig_on_finished(WebKitWebView *view, WebCtx *ctx) {
  const char *uri = view ? webkit_web_view_get_uri(view) : NULL;
  int is_file = uri && strncmp(uri, "file://", 7) == 0;
  if (ctx->migrating == 1 && is_file) {
    web_mig_dump(view, ctx);
    return;
  }
  if (ctx->migrating == 2 && !is_file) {
    web_mig_restore(view, ctx);
    return;
  }
  /* stage 3 reload landed, or anything unexpected: back to normal. */
  ctx->migrating = 0;
  web_push_audio_ctl(ctx);
  web_notify_listener_state(ctx);
  if (ctx->root_dir[0])
    web_deliver_we_properties(view, ctx);
}

static void web_mig_reset(WebCtx *ctx) {
  if (!ctx)
    return;
  ctx->migrating = 0;
  free(ctx->mig_json);
  ctx->mig_json = NULL;
}

/* A wallpaper host has no user-gesture path by design (it is a desktop
 * background, not a browser), so pages must be free to start audio/video
 * programmatically, Wallpaper Engine semantics. Without this, every
 * unmuted play() rejects with NotAllowedError while the page still
 * reports itself "playing": frozen first frame plus silence, no errors. */
static gboolean web_autoplay_policy_cb(WebKitWebView *view,
                                       WebKitPolicyDecision *dec,
                                       WebKitPolicyDecisionType type,
                                       gpointer ud) {
  WebKitWebsitePolicies *pol;
  (void)view;
  (void)ud;
  if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
    return FALSE;
  pol = webkit_website_policies_new_with_policies(
      "autoplay", WEBKIT_AUTOPLAY_ALLOW, NULL);
  if (!pol)
    return FALSE;
  webkit_policy_decision_use_with_policies(dec, pol);
  g_object_unref(pol);
  return TRUE;
}

static void web_load_changed_cb(WebKitWebView *view,
                                WebKitLoadEvent load_event, gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  if (load_event != WEBKIT_LOAD_FINISHED)
    return;
  /* A new document needs the full file list, not a diff. Clearing on finish
   * (not start) also covers --set-property arriving before the page has
   * loaded: that state must not suppress the initial event. */
  web_dir_state_free(ctx);
  if (ctx->migrating) {
    web_mig_on_finished(view, ctx);
    return;
  }
  /* the shim is re-injected per document, so re-apply the stored level */
  web_push_audio_ctl(ctx);
  web_notify_listener_state(ctx);
  if (!ctx->root_dir[0])
    return; /* only local dirs have a sibling project.json */
  web_deliver_we_properties(view, ctx);
  web_dir_refresh_all(ctx);
}

/* Never brick the wallpaper on a failed migration load: fall through to
 * the normal http load instead of sitting on an error page. */
static gboolean web_load_failed_cb(WebKitWebView *view, WebKitLoadEvent ev,
                                   const char *uri, GError *err,
                                   gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  (void)view;
  (void)ev;
  (void)err;
  if (!ctx || ctx->dead || !ctx->migrating)
    return FALSE;
  web_mig_reset(ctx);
  if (uri && strncmp(uri, "file://", 7) == 0) {
    web_load_http_uri(ctx);
    return TRUE;
  }
  return FALSE;
}

static uint64_t web_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* A dead renderer used to freeze the wallpaper forever (last frame kept
 * on screen, clock stopped, no input). Reload the view instead; stop
 * after repeated crashes so a poison page cannot respawn it in a loop. */
static void web_process_terminated_cb(WebKitWebView *view,
                                      WebKitWebProcessTerminationReason reason,
                                      gpointer ud) {
  WebCtx *ctx = (WebCtx *)ud;
  uint64_t now;
  if (!ctx || ctx->dead || view != WEBKIT_WEB_VIEW(ctx->view))
    return;
  if (reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API)
    return;
  fprintf(stderr, "xwallpaperd: web process %s, reloading '%s'\n",
          reason == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT
              ? "ran out of memory"
              : "crashed",
          ctx->path ? ctx->path : "");
  now = web_now_ms();
  if (!ctx->crash_first_ms || now - ctx->crash_first_ms > 60000) {
    ctx->crash_first_ms = now;
    ctx->crash_count = 0;
  }
  if (++ctx->crash_count > 5) {
    fprintf(stderr,
            "xwallpaperd: web process keeps dying, giving up auto-reload\n");
    return;
  }
  webkit_web_view_reload(view);
}

/* Pin GStreamer choices in the environment before the WebProcess starts.
 *
 * WEBKIT_GST_USE_PLAYBIN3: legacy playbin enables WebKit's on-disk buffering
 * (downloadbuffer) for non-live media. For a video-only webm (no audio track)
 * the download can finish before playback starts; GStreamer then reports 3%
 * buffered forever, WebKit pauses the pipeline "for buffering" and the frame
 * stays frozen at the first GOP while the page waits for 'playing' - the
 * wallpaper sits on its loading hint. playbin3 does not hit that
 * downloadbuffer stall. WebKit already uses playbin3 for MSE/Blob sources, so
 * this only changes the regular media path. An explicit value wins.
 *
 * GST_PLUGIN_FEATURE_RANK: GStreamer's OpenAL sink aborts the whole WebProcess
 * when Pulse is unreachable (pa_threaded_mainloop_start assertion); native
 * runs show autoaudiosink falls back to it once pulsesink fails. Take openal
 * out of auto-selection so a Pulse hiccup degrades to another sink instead of
 * killing the page. Inherited by the WebProcess via the environment.
 *
 * PULSE_PROP: WirePlumber persists stream mute/volume per application.name
 * and restores them on every new xwallpaperd stream. WebKit's view mute
 * (quiet, auto-pause, user mute) sets the Pulse stream mute, so a stream
 * that dies while muted leaves the next one born muted even after the view
 * is unmuted. Mark our streams transient so WirePlumber neither stores nor
 * replays those flags; xwallpaper's own state is the source of truth. */
static void web_pin_gst_env(void) {
  const char *cur;
  char *merged;
  cur = getenv("WEBKIT_GST_USE_PLAYBIN3");
  if (!cur || !cur[0])
    g_setenv("WEBKIT_GST_USE_PLAYBIN3", "1", TRUE);
  cur = getenv("GST_PLUGIN_FEATURE_RANK");
  if (!cur || !cur[0])
    g_setenv("GST_PLUGIN_FEATURE_RANK", "openalsink:NONE", TRUE);
  else if (!strstr(cur, "openal")) {
    merged = g_strjoin(",", cur, "openalsink:NONE", NULL);
    if (merged) {
      g_setenv("GST_PLUGIN_FEATURE_RANK", merged, TRUE);
      g_free(merged);
    }
  }
  cur = getenv("PULSE_PROP");
  if (!cur || !cur[0])
    g_setenv("PULSE_PROP", "state.restore-props=false", TRUE);
  else if (!strstr(cur, "state.restore-props=false")) {
    merged = g_strjoin("\n", cur, "state.restore-props=false", NULL);
    if (merged) {
      g_setenv("PULSE_PROP", merged, TRUE);
      g_free(merged);
    }
  }
}

/* Per-wallpaper isolated context: each wallpaper gets its own WebKitWebContext
 * (own Web/Network processes, which die with the wallpaper instead of
 * lingering in the shared default pool holding GPU/DMA-BUF) backed by the
 * per-wallpaper data manager above. Disk backing (unlike ephemeral) keeps
 * wallpaper settings across daemon restarts. */
static void web_set_feature_enabled(WebKitSettings *st, const char *id,
                                    gboolean enabled) {
  WebKitFeatureList *list = webkit_settings_get_all_features();
  if (!list)
    return;
  gsize n = webkit_feature_list_get_length(list);
  for (gsize i = 0; i < n; i++) {
    WebKitFeature *feature = webkit_feature_list_get(list, i);
    if (g_strcmp0(webkit_feature_get_identifier(feature), id) == 0)
      webkit_settings_set_feature_enabled(st, feature, enabled);
  }
  webkit_feature_list_unref(list);
}

/* Match WebKitGTK's default preferred-language behavior: take the effective
 * POSIX message locale (LC_ALL > LC_MESSAGES > LANG), normalize it to a BCP47
 * tag, and hand it to the isolated WebContext before the page loads. */
static void web_set_preferred_languages(WebKitWebContext *wctx) {
  const char *tag = getenv("LC_ALL");
  if (!tag || !tag[0])
    tag = getenv("LC_MESSAGES");
  if (!tag || !tag[0])
    tag = getenv("LANG");
  if (!tag || !tag[0])
    return;
  if (strcmp(tag, "C") == 0 || strcmp(tag, "POSIX") == 0 ||
      strncmp(tag, "C.", 2) == 0)
    return;
  char buf[64];
  size_t n = 0;
  for (const char *p = tag; *p && *p != '.' && *p != '@' && n + 2 < sizeof(buf);
       p++) {
    if (*p == '_')
      buf[n++] = '-';
    else
      buf[n++] = (char)g_ascii_tolower((guchar)*p);
  }
  buf[n] = '\0';
  char *dash = strchr(buf, '-');
  if (dash && strlen(dash + 1) == 2) {
    dash[1] = (char)g_ascii_toupper((guchar)dash[1]);
    dash[2] = (char)g_ascii_toupper((guchar)dash[2]);
  }
  if (!buf[0])
    return;
  const char *langs[] = {buf, NULL};
  webkit_web_context_set_preferred_languages(wctx, langs);
}

static int web_attach_context(WebCtx *ctx, XWError *err) {
  web_pin_gst_env();
  if (!ctx->wpe_display) {
    XW_ERROR_SET(err, 1, "web: no WPE display");
    return -1;
  }
  ctx->nsession = web_new_network_session(ctx);
  if (!ctx->nsession) {
    XW_ERROR_SET(err, 1, "webkit_network_session_new failed");
    return -1;
  }
  ctx->wctx = webkit_web_context_new();
  if (!ctx->wctx) {
    XW_ERROR_SET(err, 1, "webkit_web_context_new failed");
    g_object_unref(ctx->nsession);
    ctx->nsession = NULL;
    return -1;
  }
  web_set_preferred_languages(ctx->wctx);
  /* Wallpapers are one long-lived document, not a browsing session. The
   * default WEB_BROWSER cache retains decoded images/page resources for every
   * character visited: 90 switches grew WebProcess RSS 276->713MB with no
   * eviction. DOCUMENT_VIEWER keeps the same rendering path but drops that
   * cache (measured flat, ~310->343MB over the same 90 switches). */
  webkit_web_context_set_cache_model(ctx->wctx,
                                     WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);
  WebKitSettings *st = webkit_settings_new();
  /* Local wallpapers load over the embedded localhost server (file://
   * answers fetches with empty headers, which Unity WebGL builds abort
   * on). The two file-access switches stay for the migration pass and
   * single-file svg compat. */
  if (st) {
    webkit_settings_set_allow_file_access_from_file_urls(st, TRUE);
    webkit_settings_set_allow_universal_access_from_file_urls(st, TRUE);
    if (ctx->no_accel) {
      web_set_feature_enabled(st, "AcceleratedCompositing", FALSE);
      web_set_feature_enabled(st, "HardwareAcceleration", FALSE);
    }
  }
  WebKitUserContentManager *ucm = webkit_user_content_manager_new();
  if (!ucm) {
    XW_ERROR_SET(err, 1, "webkit_user_content_manager_new failed");
    if (st)
      g_object_unref(st);
    g_object_unref(ctx->wctx);
    ctx->wctx = NULL;
    g_object_unref(ctx->nsession);
    ctx->nsession = NULL;
    return -1;
  }
  ctx->view = WEBKIT_WEB_VIEW(g_object_new(
      WEBKIT_TYPE_WEB_VIEW,
      "display", WPE_DISPLAY(ctx->wpe_display),
      "web-context", ctx->wctx,
      "network-session", ctx->nsession,
      "user-content-manager", ucm,
      "settings", st,
      NULL));
  g_object_unref(ucm);
  if (st)
    g_object_unref(st);
  if (!ctx->view) {
    XW_ERROR_SET(err, 1, "WebKitWebView creation failed");
    g_object_unref(ctx->wctx);
    ctx->wctx = NULL;
    g_object_unref(ctx->nsession);
    ctx->nsession = NULL;
    return -1;
  }
  g_signal_connect(ctx->view, "context-menu",
                   G_CALLBACK(web_block_context_menu), NULL);
  g_signal_connect(ctx->view, "load-changed",
                   G_CALLBACK(web_load_changed_cb), ctx);
  g_signal_connect(ctx->view, "decide-policy",
                   G_CALLBACK(web_autoplay_policy_cb), NULL);
  g_signal_connect(ctx->view, "load-failed",
                   G_CALLBACK(web_load_failed_cb), ctx);
  g_signal_connect(ctx->view, "web-process-terminated",
                   G_CALLBACK(web_process_terminated_cb), ctx);
  web_apply_wallpaper_policy(ctx->view, ctx);
  return 0;
}

static int web_attach_view(WebCtx *ctx, XWError *err) {
  if (web_attach_context(ctx, err) != 0)
    return -1;
  web_reg_add(ctx);
  return 0;
}

/* Classify a --web input. Returns 1 = http(s) URL (load directly),
 * 2 = local dir (load <root>/<entry> via file://),
 * 3 = single .svg file (legacy file://, self-contained),
 * 0 = invalid input (err set). */
static int web_classify(const char *path, char *root, size_t rn,
                        char *entry, size_t en, XWError *err) {
  if (xw_web_is_http_url(path))
    return 1;
  if (xw_web_resolve(path, root, rn, entry, en) == 0)
    return 2;
  /* compat: single self-contained svg keeps the old file:// path */
  struct stat st;
  if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
    const char *dot = strrchr(path, '.');
    if (dot && strcasecmp(dot, ".svg") == 0)
      return 3;
    XW_ERROR_SET(err, 1, "'%.100s' is a file, not a wallpaper directory "
                 "(wrap it in a dir with index.html)", path);
    return 0;
  }
  XW_ERROR_SET(err, 1, "'%.100s' is not a wallpaper directory "
               "(need index.html inside) or http(s) URL", path);
  return 0;
}

/* Validate path and record the resolved form in ctx. Returns the
 * web_classify mode, or 0 on failure (err set). On failure ctx's resolved
 * fields are left cleared so reload() can bail without side effects. */
static int web_store_input(WebCtx *ctx, const char *path, XWError *err) {
  char root[sizeof(ctx->root_dir)], entry[sizeof(ctx->entry)];
  int mode = web_classify(path, root, sizeof(root), entry, sizeof(entry), err);
  if (mode == 0)
    return 0;
  if (mode != 2)
    web_free_parsed(ctx);
  ctx->root_dir[0] = '\0';
  ctx->entry[0] = '\0';
  if (mode == 2) {
    snprintf(ctx->root_dir, sizeof(ctx->root_dir), "%s", root);
    snprintf(ctx->entry, sizeof(ctx->entry), "%s", entry);
    web_load_props(ctx);
  }
  return mode;
}

static void web_terminate(WebCtx *ctx) {
  if (!ctx || !ctx->view)
    return;
  webkit_web_view_stop_loading(WEBKIT_WEB_VIEW(ctx->view));
#if WEBKIT_CHECK_VERSION(2, 34, 0)
  webkit_web_view_terminate_web_process(WEBKIT_WEB_VIEW(ctx->view));
#endif
}

/* Tear down the live view/context so the old wallpaper's Web/Network
 * processes die with it. The registry entry stays: it tracks the WebCtx,
 * not the view. Props/overrides/volume state are owned by the caller. */
static void web_detach_context(WebCtx *ctx) {
  if (!ctx)
    return;
  web_terminate(ctx);
  if (ctx->wpe_display)
    xw_wpe_display_drain(ctx->wpe_display);
  g_clear_object(&ctx->view);
  for (int i = 0; i < 5; i++)
    g_main_context_iteration(NULL, FALSE);
  g_clear_object(&ctx->wctx);
  g_clear_object(&ctx->nsession);
  g_clear_object(&ctx->wpe_display);
  if (ctx->http) {
    xw_web_http_stop(ctx->http);
    ctx->http = NULL;
  }
  web_mig_reset(ctx);
  ctx->origin_from_port = 0;
  ctx->origin_to_port = 0;
  ctx->origin_rewrite_added = 0;
  ctx->want_audio = 0;
  ctx->has_audio = 0;
  ctx->crash_count = 0;
  ctx->crash_first_ms = 0;
}

static int web_create_display(WebCtx *ctx, XWError *err) {
  if (!ctx->win) {
    XW_ERROR_SET(err, 1, "web: x11 host window lost");
    return -1;
  }
  /* Keep EGL available to WebKit even for --no-accel: WPE WebKit selects its
   * renderer once per process from the first display. Software rendering is
   * requested per view through WebKit feature settings instead. */
  ctx->wpe_display = xw_wpe_display_new(ctx->win, (int)ctx->win->width,
                                        (int)ctx->win->height, 0);
  if (!ctx->wpe_display) {
    XW_ERROR_SET(err, 1, "WPE display init failed");
    return -1;
  }
  return 0;
}

static void web_show_x11(WebCtx *ctx) {
  if (!ctx->wpe_display)
    return;
  xw_wpe_display_resize(ctx->wpe_display, (int)ctx->win->width,
                        (int)ctx->win->height);
  xw_wpe_display_set_visible(ctx->wpe_display, !ctx->auto_hide);
}

static void web_on_system_settings_changed(void *user_data) {
  (void)user_data;
  for (int i = 0; i < g_nviews; i++) {
    WebCtx *ctx = g_views[i];
    if (ctx && ctx->wpe_display)
      xw_wpe_apply_system_settings(WPE_DISPLAY(ctx->wpe_display));
  }
}

static int web_init(XWBackend *b, XWWindow *win, const XWBackendOpt *opt, XWError *err) {
  WebCtx *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) {
    XW_ERROR_SET(err, 1, "out of memory");
    return -1;
  }
  ctx->win = win;
  /* the master level starts at the set-time volume so a relative step has a
   * sensible origin, but nothing is pushed to the page until the user
   * actually changes it (ctl_started) */
  ctx->ctl_volume = opt->volume > 0.0 ? opt->volume : 100.0;
  ctx->ctl_muted = opt->mute ? 1 : 0;
  ctx->ctl_started = (opt->mute || (opt->volume > 0.0 && opt->volume != 100.0))
                         ? 1
                         : 0;
  ctx->fps = opt->fps;
  ctx->no_accel = opt->no_accel;
  ctx->path = strdup(opt->path);
  if (!ctx->path) {
    XW_ERROR_SET(err, 1, "out of memory");
    free(ctx);
    return -1;
  }
  if (web_store_input(ctx, ctx->path, err) == 0) {
    free(ctx->path);
    free(ctx);
    return -1;
  }
  if (xw_wpe_settings_watch_start(win->dpy, web_on_system_settings_changed,
                                  NULL) != 0) {
    free(ctx->path);
    free(ctx);
    XW_ERROR_SET(err, 1, "web: system settings watcher failed");
    return -1;
  }
  if (web_create_display(ctx, err) != 0) {
    xw_wpe_settings_watch_stop();
    free(ctx->path);
    free(ctx);
    return -1;
  }
  if (web_attach_view(ctx, err) != 0) {
    xw_wpe_settings_watch_stop();
    g_clear_object(&ctx->wpe_display);
    free(ctx->path);
    free(ctx);
    return -1;
  }
  {
    char key[2048];
    web_cache_key(ctx->root_dir, ctx->path, key, sizeof(key));
    web_cache_restore(ctx, key);
    if (ctx->n_over == 0)
      web_disk_load(ctx, key);
  }

  web_show_x11(ctx);

  b->priv = ctx;
  return 0;
}

static int web_start(XWBackend *b) {
  WebCtx *ctx = (WebCtx *)b->priv;

  char *uri;
  if (ctx->root_dir[0]) {
    /* dir mode: serve root_dir over the embedded localhost HTTP server.
     * file:// answers fetches with empty headers and Unity WebGL builds
     * abort ("both async and sync fetching of the wasm failed"): they need
     * real Content-Type/Length for streaming compile and progress. */
    XWError herr;
    char key[2048];
    memset(&herr, 0, sizeof(herr));
    if (!ctx->http) {
      /* Stable loopback origin: reuse the saved port so the wallpaper's
       * WebKit storage (Cache/IndexedDB/localStorage) survives daemon
       * restarts. When that port is gone, move to the stable fallback and
       * carry the old origin's storage over instead of silently orphaning
       * it; then pin the new port so the next start reuses it. */
      int pref = -1, actual, old = 0;
      char *datadir = NULL;
      web_cache_key(ctx->root_dir, ctx->path, key, sizeof(key));
      pref = xw_props_port_load(key);
      ctx->http = xw_web_http_start(ctx->root_dir, pref, &herr);
      if (!ctx->http)
        return -1;
      actual = xw_web_http_port(ctx->http);
      if (actual > 0 && (pref <= 0 || actual != pref)) {
        if (xw_props_migrated_done(key)) {
          if (pref > 0) {
            old = pref;
          } else {
            datadir = web_user_subdir(ctx, g_get_user_data_dir());
            old = web_newest_origin_port(datadir, actual);
          }
          if (old > 0 && old != actual &&
              web_migrate_origin_db(ctx, old, actual)) {
            ctx->origin_from_port = old;
            ctx->origin_to_port = actual;
          }
        }
        xw_props_port_save(key, actual);
      }
      g_free(datadir);
    }
    if (!ctx->origin_rewrite_added && ctx->origin_from_port > 0)
      web_add_origin_rewrite(ctx, ctx->origin_from_port, ctx->origin_to_port);
    web_cache_key(ctx->root_dir, ctx->path, key, sizeof(key));
    if (!xw_props_migrated_done(key)) {
      /* One-shot file:// -> http localStorage migration (Stage 1). */
      char *furi = web_file_uri(ctx);
      if (furi) {
        ctx->migrating = 1;
        webkit_web_view_load_uri(WEBKIT_WEB_VIEW(ctx->view), furi);
        g_free(furi);
        return 0;
      }
    }
    uri = web_http_uri(ctx);
    if (!uri)
      return -1;
  } else if (xw_web_is_http_url(ctx->path)) {
    uri = strdup(ctx->path);
  } else {
    char *abs = realpath(ctx->path, NULL);
    if (!abs) {
      return -1;
    }
    uri = g_filename_to_uri(abs, NULL, NULL);
    free(abs);
  }

  if (uri) {
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(ctx->view), uri);
    g_free(uri);
  }
  return 0;
}

static void web_stop(XWBackend *b) {
  WebCtx *ctx = (WebCtx *)b->priv;
  if (ctx && ctx->view)
    webkit_web_view_stop_loading(WEBKIT_WEB_VIEW(ctx->view));
}

/* System auto-pause: DPMS off hides the window (so the display stays off);
 * a fullscreen client keeps the window mapped and freezes the last frame so
 * translucent fullscreen windows still show the wallpaper. Both hard-mute the
 * view and pause page media/AudioContexts. auto_paused is independent of the
 * user's ctl_paused so a cycle never clears a manual pause. */
static void web_set_paused(XWBackend *b, int mode) {
  WebCtx *ctx = (WebCtx *)b->priv;
  if (!ctx || !ctx->view || !ctx->wpe_display)
    return;
  int paused = mode != XW_PAUSE_NONE;
  int hide = mode == XW_PAUSE_SCREEN;
  int was_hidden = ctx->auto_hide;
  ctx->auto_paused = paused;
  ctx->auto_hide = hide;
  if (paused) {
    web_sync_view_mute(ctx);
    web_eval(ctx,
             "window.__xwCtlFreeze&&window.__xwCtlFreeze(true);"
             "window.__xwCtlMedia&&window.__xwCtlMedia('pause');");
    if (hide)
      xw_wpe_display_set_visible(ctx->wpe_display, 0);
    else if (was_hidden)
      xw_wpe_display_set_visible(ctx->wpe_display, 1);
  } else {
    if (was_hidden)
      xw_wpe_display_set_visible(ctx->wpe_display, 1);
    web_sync_view_mute(ctx);
    web_eval(ctx, "window.__xwCtlFreeze&&window.__xwCtlFreeze(false);");
    if (!ctx->ctl_paused)
      web_eval(ctx, "window.__xwCtlMedia&&window.__xwCtlMedia('play');");
  }
  web_notify_listener_state(ctx);
}

/* 同类型复用: 同一壁纸只换 URL 重新加载; 换到不同壁纸则重建整个
 * WebKit 上下文 (新 Web/Network 进程), 否则旧页面的解码器/JS 堆/GPU
 * 缓存留在同一个 WebProcess 里, 切到低内存壁纸后 RSS 也下不来。 */
static int web_reload(XWBackend *b, const XWBackendOpt *opt, XWError *err) {
  WebCtx *ctx = (WebCtx *)b->priv;
  char old_root[sizeof(ctx->root_dir)];
  const char *old_path;
  char old_key[2048], new_key[2048];
  int same;
  if (!ctx)
    return -1;
  /* --no-accel is a view-level setting: toggling it needs a fresh view, so
   * treat an accel-only change like a different wallpaper. */
  int accel_changed = ctx->no_accel != opt->no_accel;
  snprintf(old_root, sizeof(old_root), "%s", ctx->root_dir);
  old_path = ctx->path;
  web_cache_key(old_root, old_path, old_key, sizeof(old_key));
  if (web_store_input(ctx, opt->path, err) == 0)
    return -1;
  web_cache_key(ctx->root_dir, opt->path, new_key, sizeof(new_key));
  if (old_root[0] || ctx->root_dir[0])
    same = strcmp(old_root, ctx->root_dir) == 0;
  else if (old_path && opt->path)
    same = strcmp(old_path, opt->path) == 0;
  else
    same = 0;
  if (!same) {
    web_cache_save(old_key, ctx->over, ctx->n_over);
    web_disk_save(ctx, old_key);
    web_clear_overrides(ctx);
    web_cache_restore(ctx, new_key);
    if (ctx->n_over == 0)
      web_disk_load(ctx, new_key);
  } else {
    web_prune_overrides(ctx);
    web_cache_save(new_key, ctx->over, ctx->n_over);
    web_disk_save(ctx, new_key);
  }
  ctx->fps = opt->fps;
  ctx->no_accel = opt->no_accel;
  free(ctx->path);
  ctx->path = strdup(opt->path);
  if (!ctx->path)
    return -1;
  if (same && !accel_changed)
    return web_start(b);
  web_detach_context(ctx);
  ctx->media_want = 0;
  memset(ctx->media_seen, 0, sizeof(ctx->media_seen));
  if (web_create_display(ctx, err) != 0)
    return -1;
  if (web_attach_context(ctx, err) != 0) {
    g_clear_object(&ctx->wpe_display);
    return -1;
  }
  web_show_x11(ctx);
  return web_start(b);
}

static void web_destroy(XWBackend *b) {
  if (!b || !b->priv)
    return;
  WebCtx *ctx = (WebCtx *)b->priv;
  b->priv = NULL;
  ctx->dead = 1;
  web_reg_remove(ctx);
  web_terminate(ctx);
  if (ctx->wpe_display)
    xw_wpe_display_drain(ctx->wpe_display);
  g_clear_object(&ctx->view);
  {
    char key[2048];
    web_cache_key(ctx->root_dir, ctx->path, key, sizeof(key));
    web_cache_save(key, ctx->over, ctx->n_over);
    web_disk_save(ctx, key);
  }
  web_free_props(ctx);
  web_dir_state_free(ctx);
  /* Let the destroy finalize promptly so the view releases its GPU/DMA-BUF
   * handles without waiting for the next daemon poll tick. */
  for (int i = 0; i < 5; i++)
    g_main_context_iteration(NULL, FALSE);
  g_clear_object(&ctx->wctx);
  g_clear_object(&ctx->nsession);
  g_clear_object(&ctx->wpe_display);
  if (ctx->http)
    xw_web_http_stop(ctx->http);
  xw_wpe_settings_watch_stop();
  web_mig_reset(ctx);
  free(ctx->path);
  free(ctx);
}

static int web_handle_present_event(WebCtx *ctx, XEvent *ev) {
  if (!ev || ev->type != GenericEvent)
    return 0;
  int matches = 0;
  for (int i = 0; i < g_nviews; i++) {
    if (g_views[i] && g_views[i]->wpe_display &&
        xw_wpe_display_present_event_match(g_views[i]->wpe_display, ev)) {
      matches = 1;
      break;
    }
  }
  if (!matches)
    return 0;
  Display *dpy = ev->xcookie.display;
  if (!dpy)
    dpy = ctx->win->dpy;
  if (!dpy)
    return 1;
  if (XGetEventData(dpy, &ev->xcookie)) {
    if (ev->xcookie.evtype == PresentCompleteNotify) {
      XPresentCompleteNotifyEvent *ce =
          (XPresentCompleteNotifyEvent *)ev->xcookie.data;
      if (ce) {
        for (int i = 0; i < g_nviews; i++) {
          XWWpeDisplay *display =
              g_views[i] ? g_views[i]->wpe_display : NULL;
          if (display &&
              xw_wpe_display_handle_present_complete(
                  display, ce->window, ce->serial_number, ce->msc, ce->kind))
            break;
        }
      }
    } else if (ev->xcookie.evtype == PresentIdleNotify) {
      XPresentIdleNotifyEvent *ie =
          (XPresentIdleNotifyEvent *)ev->xcookie.data;
      if (ie) {
        for (int i = 0; i < g_nviews; i++) {
          XWWpeDisplay *display =
              g_views[i] ? g_views[i]->wpe_display : NULL;
          if (display &&
              xw_wpe_display_handle_present_idle(display, ie->window,
                                                 ie->serial_number))
            break;
        }
      }
    }
    XFreeEventData(dpy, &ev->xcookie);
  }
  return 1;
}

static int web_on_event(XWBackend *b, XEvent *ev) {
  WebCtx *ctx = (WebCtx *)(b ? b->priv : NULL);
  if (!ctx || !ctx->win || !ev)
    return 0;
  if (ev->type == GenericEvent)
    return web_handle_present_event(ctx, ev);
  if (ev->type == ConfigureNotify) {
    ctx->win->width = (unsigned int)ev->xconfigure.width;
    ctx->win->height = (unsigned int)ev->xconfigure.height;
    if (ctx->wpe_display)
      xw_wpe_display_resize(ctx->wpe_display, (int)ctx->win->width,
                            (int)ctx->win->height);
    return 1;
  }
  if (ctx->wpe_display &&
      xw_wpe_display_handle_xevent(ctx->wpe_display, ev))
    return 1;
  return 0;
}

XWBackend *xw_web_backend_new(void) {
  static XWBackend backend = {
    .name = "web",
    .uses_glib = 1,
    .init = web_init,
    .start = web_start,
    .stop = web_stop,
    .destroy = web_destroy,
    .on_event = web_on_event,
    .control = web_control,
    .get_ctl = web_get_ctl,
    .set_paused = web_set_paused,
    .list_props = web_list_props,
    .set_prop = web_set_prop,
    .clear_props = web_clear_props,
    .reload = web_reload,
    .init_wl = NULL,
    .start_wl = NULL,
    .destroy_wl = NULL,
    .reload_wl = NULL,
  };
  return &backend;
}


static WebCtx *web_ctx_for_tests(const void *b) {
  if (b) {
    const XWBackend *backend = b;
    return backend->priv;
  }
  return g_nviews > 0 ? g_views[0] : NULL;
}

void *xw_web_view_for_tests(const void *backend) {
  WebCtx *ctx = web_ctx_for_tests(backend);
  return ctx ? ctx->view : NULL;
}

int xw_web_view_visible_for_tests(const void *backend) {
  WebCtx *ctx = web_ctx_for_tests(backend);
  return ctx ? xw_wpe_display_visible(ctx->wpe_display) : 0;
}

int xw_web_dma_frames_for_tests(const void *backend) {
  WebCtx *ctx = web_ctx_for_tests(backend);
  return ctx ? xw_wpe_display_dma_frames(ctx->wpe_display) : 0;
}

int xw_web_shm_frames_for_tests(const void *backend) {
  WebCtx *ctx = web_ctx_for_tests(backend);
  return ctx ? xw_wpe_display_shm_frames(ctx->wpe_display) : 0;
}

int xw_web_patch_origin_for_tests(const char *src, const char *dst, int from,
                                 int to) {
  return web_write_origin_patched(src, dst, from, to);
}
