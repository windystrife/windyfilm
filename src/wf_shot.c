/* wf_shot.c - WindyFilm shot pipeline (WindyStrife): the worker task, the look of a shot (struct wf_look), the dispatch on
 * (frame format, output), the chunk loop with the effects, the shot log and EXIF entries, the Log + LUT tables, and the
 * film table pack ML/DATA/WFFILMS.DAT.
 *
 * Request flow: a Canon develop task enters our hook (camera layer, wf_cam_*.c), which gates the call, fills a struct
 * wf_frame and calls wf_shot_run(): one request at a time (wf_lock), handed to the worker film_yuv (prio 0x1C) through
 * wf_go, the hook task blocking on wf_done until the worker has finished writing the buffer. The worker never logs and
 * never does file I/O: results go through a single-producer event ring that wf_task turns into log lines, the per-shot
 * summary and the EXIF entry (wf_shot_poll).
 *
 * Look: resolved once per NN / TOP request from the state (wf_look_now); a BOT half uses its TOP's look, film table,
 * Log + LUT decision, effect decision and seed, so a frame is never half graded.
 *
 * Shared state between wf_task and the worker (one in-order core, compiler barriers):
 *   the film table: wf_task loads it from the pack into one of two buffers and publishes it by one pointer store; the
 *     worker holds the buffer it builds from (wf_ws_hold), wf_task never writes a published or held buffer.
 *   Log + LUT tables: wf_task clears wf_ll_have, waits until the worker is idle (or parked) and no BOT half is owed the
 *     tables, rewrites / frees them, publishes wf_ll_have last.
 *   effect state: wf_fx.c, the same protocol (fx_wait).
 *   A worker waiting for wf_task (film table, effect keys) sits "parked" (wf_parked): wf_task's wait loops count it idle.
 *
 * RAW input (docs/DESIGN.md 3.1): RAW develop "B" (wf_rawb.c) takes a WF_FMT_RAW14 frame at wf_dispatch() and writes
 * UYVY8 into frame.dst; the look's own stage then runs on dst (films: the film table + effects on the sRGB base
 * develop; Log + LUT: the effects only, the cube is in the develop; plain log: nothing). A WF_FMT_LOG16 buffer for a
 * 16-bit look path stays reserved. */
#include "wf_core.h"
#include "wf_film.h"
#include "wf_loglut.h"
#include "wf_fx.h"
#include "wf_rawb.h"

extern int  task_create(const char *name, uint32_t prio, uint32_t stack, void *entry, void *arg);
extern void *create_named_semaphore(const char *name, int initial);
extern unsigned int task_max;                    /* DryOS: the size of its task table (ML .sym) */
extern int  get_task_info_by_id(int, int, void *);
extern int  take_semaphore(void *sem, int timeout_ms);
extern int  give_semaphore(void *sem);
extern uint64_t get_us_clock(void);
extern void *FIO_OpenFile(const char *name, unsigned mode);
extern int   FIO_ReadFile(void *f, void *buf, size_t n);
extern void  FIO_CloseFile(void *f);
extern int   FIO_GetFileSize(const char *name, uint32_t *size);
extern int64_t FIO_SeekSkipFile(void *f, int64_t pos, int whence);
#define WF_WORKER_PRIO 0x1C                      /* below Canon GUI (0x19), above TaskMain (0x1D) */
#define WF_SHOT_LINE 110                         /* a log line holds 120 chars with the time prefix */

volatile int wf_busy, wf_parked, wf_half_valid, wf_half_h, wf_half_g, wf_half_m;
volatile int wf_pv_busy, wf_req_live;
static void *wf_lock, *wf_go, *wf_done;
static volatile int wf_worker_ok;
static struct wf_frame wf_req;                   /* the request (copied by wf_shot_run) */
static volatile int wf_req_status;

int wf_worker_up(void) { return wf_worker_ok; }
int wf_yuv_active(void) { return wf_cam_shot_ok() && !wf_unloading; }
/* halation (+ bloom) is built for the 3:2 frame: aspect 0, or -1 = never reported (taken as 3:2) */
int wf_aspect_has_halo(int aspect) { return aspect <= 0; }

/* ------------------------------------------------------------------ chunks through the cached scratch */
/* 8-word LDM/STM bursts: r0 dst, r1 src, r2 words, a multiple of 8 and > 0 (no LDRD / STRD) */
extern void wf_copy8(uint32_t *dst, const uint32_t *src, int words);
__asm__(".text\n .align 2\n .global wf_copy8\n .type wf_copy8, %function\n"
        "wf_copy8:\n"
        " stmfd sp!, {r4-r10}\n"
        "1: ldmia r1!, {r3-r10}\n"
        " stmia r0!, {r3-r10}\n"
        " subs r2, r2, #8\n"
        " bgt 1b\n"
        " ldmfd sp!, {r4-r10}\n"
        " bx lr\n"
        " .size wf_copy8, .-wf_copy8\n");

void wf_copyw(uint32_t *d, const uint32_t *s, int n)
{
    int m8 = n & ~7;
    if (m8)
        wf_copy8(d, s, m8);
    for (int i = m8; i < n; i++)
        d[i] = s[i];
}

/* the frame is the uncached alias: 288-word bursts (TCC places sections 16-aligned; nothing needs more) */
static uint32_t wf_scr[WF_CHUNK] __attribute__((aligned(32)));

static void wf_chunks(uint32_t *buf, int n, wf_words_fn *fn, int arg)
{
    for (int o = 0; o < n; o += WF_CHUNK) {
        int m = n - o < WF_CHUNK ? n - o : WF_CHUNK;
        wf_copyw(wf_scr, buf + o, m);
        fn(wf_scr, m, arg);
        wf_copyw(buf + o, wf_scr, m);
    }
}

/* words of the next segment: at most a chunk, never past the end of a row (x0 = pixel position in the row), so every
 * effect call is one row segment (EOS M rows are whole chunks; a 5D2 half row is 2808 words) */
static int wf_seg(int left, int x0, int W)
{
    int r = (W - x0) / 2, m = left < WF_CHUNK ? left : WF_CHUNK;
    return m < r ? m : r;
}

static uint32_t wf_us(void) { return (uint32_t)get_us_clock(); }
static uint32_t wf_dt(uint32_t a, uint32_t b) { return b - a; }

/* ------------------------------------------------------------------ the look of a shot */
int wf_cat_index(int id);
/* the variant a shot really uses: the wanted one if the film HAS it, else the film's first variant (a chain film:
 * WF_PRINT_CHAIN_DEF when it has it, as wf_menu.c wf_print_first, so the shot uses the print the row shows); and if
 * the pack does not CARRY that variant at all, the first variant it does carry (the chain films have no Scan - their
 * variants are the print stocks - so the fallback is what makes them usable). A variant the pack carries but whose
 * table fails its checksum is kept, not swapped: the shot then ends with ": notab" as it always did. */
static int wf_variant_eff(int k, int v)
{
    const struct wf_film *f = &wf_films[k];
    int w;
    if (v < 0 || v >= WF_NPRINTS || !(f->prints & (1u << v))) {
        if (!(f->prints & (1u << WF_PRINT_SCAN)) && (f->prints & (1u << WF_PRINT_CHAIN_DEF)))
            v = WF_PRINT_CHAIN_DEF;
        else {
            for (v = 0; v < WF_NPRINTS && !(f->prints & (1u << v)); v++)
                ;
            if (v >= WF_NPRINTS)
                v = WF_PRINT_SCAN;
        }
    }
    if (wf_ws_state() == 1 && !wf_ws_listed(k, v)) {
        for (w = 0; w < WF_NPRINTS; w++)
            if ((f->prints & (1u << w)) && wf_ws_listed(k, w)) {
                v = w;
                break;
            }
    }
    return v;
}

/* the Paper row in range (wf_core.h); here, not in wf_menu.c, so the darkroom WASM needs only the variable */
int wf_paper_t(void)
{
    int p = wf_paper;
    return p > WF_PAPER_GLOSSY && p < WF_NPAPER ? p : WF_PAPER_GLOSSY;
}

static int wf_look_at(struct wf_look *lk, int out, int k, int c, int l)
{
    int s = wf_strength;
    memset(lk, 0, sizeof *lk);
    lk->row = -1;
    lk->curve = c >= 1 && c <= WF_NCURVE ? c : WF_CURVE_VLOG;
    lk->flut = l > 0 && l < WF_FLUT_N ? l : 0;
    lk->lei = (int8_t)wf_lut_ei_t();
    lk->incurve = (uint8_t)wf_incurve_t();
    lk->strength = s >= 0 && s < WF_NSTRENGTH ? s : 1;
    lk->grain = (uint8_t)wf_grain; lk->halo = (uint8_t)wf_halo; lk->mist = (uint8_t)wf_mist;
    lk->bloom = (uint8_t)wf_bloom; lk->gauge = (uint8_t)wf_gauge;
    lk->light = (uint8_t)wf_light;
    switch (out) {
    case WF_OUT_FILM:
        if (k < 0 || (wf_films[k].flags & (WF_F_LUTCAN | WF_F_READY)) != WF_F_READY) {
            lk->output = WF_OUT_OFF;
            lk->why = 1;                         /* no film loaded (or a can: Log + LUT is its output) */
            break;
        }
        lk->output = WF_OUT_FILM;
        lk->row = (int16_t)k;
        lk->variant = (uint8_t)wf_variant_eff(k, wf_print);
        if (wf_sg_has(k, lk->variant)) {         /* a film-stage pair: its knob rows pick a composed table */
            struct wf_sg_knobs kn;
            wf_sg_knobs_now(&kn);
            lk->stk = wf_sg_key(&kn);
            if (lk->stk) {
                lk->sexp = (int8_t)kn.fexp;
                lk->spush = (int8_t)kn.push;
                lk->scomp = (uint8_t)kn.comp;
                for (int c = 0; c < 3; c++)
                    lk->sprn[c] = (int8_t)kn.prn[c];
                lk->siie = (uint8_t)kn.iie;
                lk->sbl = (uint8_t)kn.bleach;
                lk->spbl = (uint8_t)kn.pbleach;
                lk->snn = (uint8_t)kn.nneg;
                lk->snp = (uint8_t)kn.nprn;
            }
        }
        lk->hl = (int8_t)wf_hl_t();
        lk->sh = (int8_t)wf_sh_t();
        lk->paper = (uint8_t)wf_paper_t();
        lk->ftflags = wf_cat_ftflags[k] | WF_FT_S(wf_strength_pct(lk->strength)) | WF_FT_HS(lk->hl, lk->sh)
                    | WF_FT_PAPER(lk->paper);
        lk->post = WF_POST_FILM + k;
        break;
    case WF_OUT_LOG:
        lk->output = WF_OUT_LOG;
        break;
    case WF_OUT_LLUT:
        lk->output = WF_OUT_LLUT;
        lk->post = WF_POST_LLUT;
        lk->hl = (int8_t)wf_hl_t();               /* the menu's; a shot gets the tables' (wf_dispatch) */
        lk->sh = (int8_t)wf_sh_t();
        lk->paper = (uint8_t)wf_paper_t();
        if (k >= 0 && wf_cat_lut[k] && wf_cat_lut[k] == lk->flut)
            lk->row = (int16_t)k;                /* its Film LUT can is loaded: the shot is titled by the can */
        break;
    default:
        lk->output = WF_OUT_OFF;
        break;
    }
    return lk->output;
}

int wf_look_now(struct wf_look *lk)
{
    return wf_look_at(lk, wf_out, wf_cat_index(wf_film_id), wf_curve, wf_flut);
}

/* the look with film id loaded, as wf_load would set it: a film on its tables, a can on its cube's own curve + LUT.
 * An unknown id is the look now. The browser greys its rows by the film under the cursor with this, before SET
 * (owner 11-16); wf_row_avail_for takes the loaded film's look now itself (its output and curve as the user set them),
 * so this file needs nothing of wf_menu.c beyond the state wf_look_now reads (the darkroom WASM stubs that). */
int wf_look_for(struct wf_look *lk, int id)
{
    int k = wf_cat_index(id);
    if (k < 0)
        return wf_look_now(lk);
    if (wf_films[k].flags & WF_F_LUTCAN) {
        int l = wf_cat_lut[k];
        return wf_look_at(lk, WF_OUT_LLUT, k, WF_FLUT_CURVE(l), l);
    }
    return wf_look_at(lk, WF_OUT_FILM, k, wf_curve, wf_flut);
}

int wf_post_now(void)
{
    struct wf_look lk;
    wf_look_now(&lk);
    return lk.post;
}

/* ------------------------------------------------------------------ Log + LUT tables (wf_task writes, worker reads) */
static struct wf_lltabs *wf_ll_tabs;             /* 181,356 B, malloc'd only while Log + LUT is the output */
static volatile int wf_ll_have, wf_ll_loading;
static volatile int wf_ll_have_lut, wf_ll_have_ei, wf_ll_have_inc, wf_ll_have_hs, wf_ll_have_pap;
static int wf_ll_tried, wf_ll_tried_lut, wf_ll_tried_ei, wf_ll_tried_inc, wf_ll_tried_hs, wf_ll_tried_pap;
/* Highlights / Shadows on Log + LUT: the loaded tables' N before the bend (the .FRT cache holds the tables unbent), so a
   change of only Highlights / Shadows bends N again without a card read; WF_FT_HS packing (0 = 0 / 0) */
static uint8_t wf_ll_n0[256];
static int wf_ll_hs_now(void) { return WF_FT_HS(wf_hl_t(), wf_sh_t()); }
static volatile int wf_half_ll;                  /* curve the TOP half was graded with, 0 = plain */
static int wf_ll_rc[WF_NCURVE] = { -1, -1, -1, -1, -1 };
static struct wf_ll_info wf_ll_inf[WF_NCURVE];

int wf_ll_ready(int post)
{
    if (post != WF_POST_LLUT)
        return 1;
    int c = wf_curve;
    return wf_ll_have && wf_ll_have == c;
}
int wf_ll_have_curve(void) { return wf_ll_have; }
void *wf_ll_tables(void) { return wf_ll_tabs; }

int wf_post_want(void)
{
    int p = wf_post_now();
    return p && wf_yuv_active() && wf_ll_ready(p) ? p : 0;
}

/* menu: -2 loading or about to load, -1 not tried, else the last result */
int wf_ll_state(int curve)
{
    if (curve < 1 || curve > WF_NCURVE)
        return -1;
    if (wf_ll_loading == curve || (wf_out == WF_OUT_LLUT && wf_curve == curve
                                   && (wf_ll_tried != curve || wf_ll_tried_lut != wf_flut || wf_ll_tried_ei != wf_lut_ei_t()
                                       || wf_ll_tried_inc != wf_incurve_t() || wf_ll_tried_hs != wf_ll_hs_now()
                                       || wf_ll_tried_pap != wf_paper_t())))
        return -2;
    return wf_ll_rc[curve - 1];
}

static void wf_ll_poll(void)
{
    int c = wf_curve, l = wf_flut;
    /* for shots only (wf_look_use): a roll in the camera keeps Canon's JPEG, a darkroom run's develop holds the cube */
    int want = wf_yuv_active() && wf_look_use() == WF_LU_SHOTS && wf_out == WF_OUT_LLUT && c >= 1 && c <= WF_NCURVE ? c : 0;
    int lut = want && l > 0 && l < WF_FLUT_N ? l : 0;
    int ei = want ? wf_lut_ei_t() : 0, inc = want ? wf_incurve_t() : 0, hs = want ? wf_ll_hs_now() : 0;
    int pap = want ? wf_paper_t() : 0;
    int same = want == wf_ll_tried && lut == wf_ll_tried_lut && ei == wf_ll_tried_ei && inc == wf_ll_tried_inc;
    if (same && hs == wf_ll_tried_hs && pap == wf_ll_tried_pap)
        return;
    int had = wf_ll_have;
    wf_ll_have = 0;                              /* new shots stop using the tables */
    WF_BARRIER();
    /* wait until nothing reads them: a shot in the worker (not parked: a parked worker holds a film, never these),
     * a preview frame, then the BOT half of a TOP graded with them (5 s) */
    for (int t = 0, tb = 0;;) {
        int busy = wf_busy && !wf_parked;
        int owed = wf_half_valid && wf_half_ll;
        busy |= wf_busy && !wf_parked;
        busy |= wf_pv_busy;
        if (busy) {
            if (++t > 1000) {                    /* stuck for 10 s: keep the tables, retry later */
                wf_ll_have = had;
                return;
            }
        } else if (owed) {
            if (++tb > 500) {
                wf_half_ll = 0;
                WF_BARRIER();
                wf_log("lut: no BOT half in 5 s, that shot is half graded");
                continue;
            }
        } else {
            break;
        }
        wf_ws_poll();
        msleep(10);
    }
    wf_ll_tried_hs = hs;
    /* only Highlights / Shadows changed, no paper before or now: bend N again, no load. A paper is the tables' last step
       (wf_ll_paper, after the bend), so with one any change loads the tables again (the .FRT: a cache hit) */
    if (same && !pap && !wf_ll_tried_pap && want && had == want && wf_ll_tabs) {
        memcpy(wf_ll_tabs->N, wf_ll_n0, sizeof wf_ll_n0);
        wf_hs_bend(wf_ll_tabs->N, WF_FT_HOF(hs), WF_FT_SHOF(hs));
        wf_log("lut: highlights %s shadows %s", wf_hs_text(WF_FT_HOF(hs)), wf_hs_text(WF_FT_SHOF(hs)));
        wf_ll_have_hs = hs;
        WF_BARRIER();
        wf_ll_have = want;
        wf_gen_bump();
        return;
    }
    wf_ll_tried = want;
    wf_ll_tried_lut = lut;
    wf_ll_tried_ei = ei;
    wf_ll_tried_inc = inc;
    wf_ll_tried_pap = pap;
    if (wf_ll_tabs && !want) {
        __mem_free(wf_ll_tabs);
        wf_ll_tabs = 0;
    }
    if (!want)
        return;
    struct wf_ll_info *in = &wf_ll_inf[want - 1];
    char cn[WF_LL_NAME], fn[WF_LL_NAME];
    const char *cp = wf_loglut_name(cn, want, lut, 0), *nm = cp ? cp + 8 : "?";
    int rc = WF_LL_E_NOMEM, t0 = get_ms_clock();
    if (!wf_ll_tabs)
        wf_ll_tabs = __mem_malloc(sizeof *wf_ll_tabs, 0, "wf_shot.c", __LINE__);
    wf_ll_loading = want;
    wf_ll_ei = ei;
    wf_ll_auto = lut != 0 && !WF_FLUT_DISP(lut); /* Film LUT cubes: exposed for 18 % grey -> 118 (Technical, Leica Vivid: as is) */
    wf_ll_disp = WF_FLUT_DISP(lut);              /* Leica Vivid: the cube reads the JPEG's sRGB codes, no log */
    wf_ll_incurve = inc;                         /* a Canon curve slot instead of sRGB (cache key bits 17-18) */
    if (wf_ll_tabs && cp)
        rc = wf_loglut_load_cached(cp, wf_loglut_name(fn, want, lut, 1), want, wf_ll_tabs, in);
    else
        in->line = 0;
    int ms = get_ms_clock() - t0;
    wf_ll_rc[want - 1] = rc;
    wf_ll_loading = 0;
    if (rc == WF_LL_OK) {
        memcpy(wf_ll_n0, wf_ll_tabs->N, sizeof wf_ll_n0);
        wf_hs_bend(wf_ll_tabs->N, WF_FT_HOF(hs), WF_FT_SHOF(hs));   /* after the cache write: the .FRT stays unbent */
        wf_ll_paper(wf_ll_tabs, pap);                                /* last (Glossy: nothing), the .FRT without it */
        char eis[64] = "";
        int n = 0, av = (int8_t)wf_ll_tabs->pad[0];
        int ch = wf_incurve > WF_INC_SRGB && wf_incurve < WF_INC_N && wf_ll_curve_have(wf_incurve) ? wf_incurve : 0;
        int why = wf_style_why(ch);
        if (inc)                                 /* the curve, with what the camera reported (base ff / c-10: not yet) */
            n = snprintf(eis, sizeof eis, " in-%s b%02x c%d", inc == WF_INC_FILM1 ? "film1" : "neutral",
                         wf_style_base() & 0xff, wf_style_con());
        else if (ch && why == WF_PSW_BASE)       /* a curve chosen, the camera's style does not fit it */
            n = snprintf(eis, sizeof eis, " srgb(base %02x)", wf_style_base());
        else if (ch && why == WF_PSW_CONTRAST)
            n = snprintf(eis, sizeof eis, " srgb(contrast %d)", wf_style_con());
        else if (ch)
            n = snprintf(eis, sizeof eis, " srgb(style %02x)", wf_style_raw());
        if (ei)
            n += snprintf(eis + n, sizeof eis - n, " ei%s%d/3", ei < 0 ? "-" : "+", ei < 0 ? -ei : ei);   /* no %+d */
        if (wf_ll_tabs->pad[1] == WF_LL_AUTO_MARK) {
            int a = av < 0 ? -av : av, u = 0;
            while (a >= 10) { a -= 10; u++; }
            n += snprintf(eis + n, sizeof eis - n, " auto%s%d.%dEV", av < 0 ? "-" : "+", u, a);
        }
        if (hs && n < (int)sizeof eis)
            n += snprintf(eis + n, sizeof eis - n, " hl%s sh%s", wf_hs_text(WF_FT_HOF(hs)), wf_hs_text(WF_FT_SHOF(hs)));
        if (pap && n < (int)sizeof eis)
            snprintf(eis + n, sizeof eis - n, " paper %s", wf_paper_name(pap));
        wf_log("lut %s %d^3 %s %dms c%d s%d%s%s '%s'", nm, in->n, in->cached ? "cache" : "ok", ms,
               in->clamped, in->skipped, in->domain ? " dom" : "", eis, in->title);
        wf_ll_have_lut = lut;
        wf_ll_have_ei = ei;
        wf_ll_have_inc = inc;
        wf_ll_have_hs = hs;
        wf_ll_have_pap = pap;
        WF_BARRIER();
        wf_ll_have = want;                       /* published last */
    } else {
        wf_log("lut %s err %d %s line %d (%dms)", nm, rc, wf_loglut_errstr(rc), in->line, ms);
        if (wf_ll_tabs) {
            __mem_free(wf_ll_tabs);
            wf_ll_tabs = 0;
        }
    }
    wf_gen_bump();
}

/* ------------------------------------------------------------------ ML/DATA/WFFILMS.DAT (docs/DESIGN.md 4.3) */
#define WF_WS_PACK   "ML/DATA/WFFILMS.DAT"
#define WF_WS_WORDS  4913
#define WF_WS_BYTES  (WF_WS_WORDS * 4)
#define WF_WS_HDR    32
#define WF_WS_IENT   24
#define WF_WS_CHUNK  8192
#define WF_WS_WAIT_MS 1000                       /* worker: a table being loaded */
#define WF_WS_MAXROW 128                         /* catalogue rows (ids 26..127: at most 102) */
#define WF_WS_KEYS   (WF_WS_MAXROW * WF_NPRINTS)
#define WF_WS_KEY(row, v) ((row) * WF_NPRINTS + (v))
struct wf_wsbuf { uint32_t T[WF_WS_WORDS]; int key; uint32_t ser, stk; };   /* stk: film-stage knob key, 0 = pack's */
static struct wf_wsbuf wf_wsb[2];
static struct wf_wsbuf *volatile wf_ws_pub;
static const struct wf_wsbuf *volatile wf_ws_hold;
static uint32_t wf_ws_off[WF_WS_KEYS], wf_ws_fnv[WF_WS_KEYS];
static volatile uint8_t wf_ws_ok[WF_WS_KEYS];
static uint8_t wf_ws_checked[WF_WS_KEYS];
static volatile int wf_ws_st;                    /* 0 index not read, 1 read, < 0 missing (-1) / bad (-2..) */
static uint32_t wf_ws_serial;
static int wf_ws_sweep_i, wf_ws_shot_key = -1, wf_ws_waited;
static uint32_t wf_ws_shot_ser, wf_ws_shot_stk;
static int wf_half_ws;

int wf_ws_state(void) { return wf_ws_st; }
int wf_ws_has(int row, int v)
{
    return row >= 0 && row < wf_nfilms && row < WF_WS_MAXROW && v >= 0 && v < WF_NPRINTS && wf_ws_st == 1
        && wf_ws_ok[WF_WS_KEY(row, v)];
}
/* the pack's index LISTS this film and variant, whatever became of its table afterwards: a table that fails its
 * checksum is listed but not good, and that difference is what keeps a corrupt table from being swapped for another
 * look (the shot must end with ": notab") while a variant the pack simply does not carry falls back to one it does. */
int wf_ws_listed(int row, int v)
{
    return row >= 0 && row < wf_nfilms && row < WF_WS_MAXROW && v >= 0 && v < WF_NPRINTS && wf_ws_st == 1
        && wf_ws_off[WF_WS_KEY(row, v)] != 0;
}

static uint32_t wf_fnv1(uint32_t h, const uint8_t *p, uint32_t n)
{
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}
static uint32_t wf_u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* n bytes at pos into p (0 = checksum only) through the DMA buffer; words: table words checked on the way (top byte 0) */
static int wf_ws_rd(void *f, char *dma, uint32_t pos, uint8_t *p, uint32_t n, uint32_t *h, int words)
{
    if (FIO_SeekSkipFile(f, pos, 0) != (int64_t)pos)
        return -1;
    while (n) {
        int k = n > WF_WS_CHUNK ? WF_WS_CHUNK : (int)n;
        if (FIO_ReadFile(f, dma, k) != k)
            return -1;
        *h = wf_fnv1(*h, (const uint8_t *)dma, k);
        if (words)
            for (int i = 0; i + 3 < k; i += 4)
                if (((const uint8_t *)dma)[i + 3])
                    return -6;
        if (p) {
            memcpy(p, dma, k);
            p += k;
        }
        n -= k;
    }
    return 0;
}

static void wf_ws_index(void)
{
    uint32_t sz = 0, h = 2166136261u;
    int rc = -1, nok = 0, t0 = get_ms_clock();
    void *f = 0;
    uint8_t *ix = 0;
    char *dma = __mem_malloc(WF_WS_CHUNK, WF_MEM_DMA | WF_MEM_TMP, "wf_shot.c", __LINE__);
    if (!dma)
        return;
    if (FIO_GetFileSize(WF_WS_PACK, &sz) == 0 && (f = FIO_OpenFile(WF_WS_PACK, 0)) != 0) {
        uint8_t hd[WF_WS_HDR];
        rc = wf_ws_rd(f, dma, 0, hd, WF_WS_HDR, &h, 0) ? -2 : 0;
        uint32_t n = hd[6] | hd[7] << 8, ioff = wf_u32(hd + 16), doff = wf_u32(hd + 20);
        if (!rc && (hd[0] != 'W' || hd[1] != 'F' || hd[2] != 'F' || hd[3] != 'T' || (hd[4] | hd[5] << 8) != 1
                    || wf_u32(hd + 8) != WF_WS_WORDS || wf_u32(hd + 12) != WF_WS_BYTES || ioff != WF_WS_HDR
                    || n == 0 || n > 1024 || doff < ioff + n * WF_WS_IENT || doff > sz))
            rc = -3;                             /* not our pack (format / version) */
        if (!rc && !(ix = __mem_malloc(n * WF_WS_IENT, WF_MEM_TMP, "wf_shot.c", __LINE__)))
            rc = -4;
        h = 2166136261u;
        if (!rc && (wf_ws_rd(f, dma, ioff, ix, n * WF_WS_IENT, &h, 0) || h != wf_u32(hd + 24)))
            rc = -5;                             /* index unreadable / its checksum */
        for (uint32_t i = 0; !rc && i < n; i++) {
            const uint8_t *e = ix + i * WF_WS_IENT;
            int k = wf_cat_index(e[0]), v = e[1];
            uint32_t off = wf_u32(e + 12);
            if (k < 0 || k >= WF_WS_MAXROW || v >= WF_NPRINTS || (wf_films[k].flags & WF_F_LUTCAN)
                || (e[2] & 3) != (wf_cat_ftflags[k] & 3) || wf_u32(e + 16) != WF_WS_BYTES
                || off < doff || off > sz || sz - off < WF_WS_BYTES)
                continue;                        /* not in this build's catalogue / bad place */
            const char *code = wf_films[k].code;
            int same = 1, end = 0;
            for (int c = 0; c < 8; c++) {
                char cc = end ? 0 : code[c];
                if (!cc)
                    end = 1;
                same &= e[4 + c] == (uint8_t)cc;
            }
            int key = WF_WS_KEY(k, v);
            if (!same || wf_ws_ok[key])
                continue;                        /* id and code must both match (and once) */
            wf_ws_off[key] = off;
            wf_ws_fnv[key] = wf_u32(e + 20);
            wf_ws_ok[key] = 1;
            nok++;
        }
    }
    if (ix) __mem_free(ix);
    if (dma) __mem_free(dma);
    if (f) FIO_CloseFile(f);
    if (rc == -4)
        return;                                  /* no memory for the index: next poll */
    wf_ws_st = rc ? rc : 1;
    if (rc)
        wf_log("pack %s %s (%d): films stay plain", WF_WS_PACK, rc == -1 ? "missing" : "bad", rc);
    else
        wf_log("pack ok: %d tables, index %dms, catalog %d films", nok, get_ms_clock() - t0, wf_nfilms);
    wf_gen_bump();
}

static int wf_ws_read(int key, uint32_t *T)
{
    uint32_t h = 2166136261u;
    void *f = FIO_OpenFile(WF_WS_PACK, 0);
    char *dma = f ? __mem_malloc(WF_WS_CHUNK, WF_MEM_DMA | WF_MEM_TMP, "wf_shot.c", __LINE__) : 0;
    int rc = !f ? -1 : !dma ? -2 : wf_ws_rd(f, dma, wf_ws_off[key], (uint8_t *)T, WF_WS_BYTES, &h, 1);
    if (!rc && h != wf_ws_fnv[key])
        rc = -4;
    if (dma) __mem_free(dma);
    if (f) FIO_CloseFile(f);
    return rc;
}

static void wf_ws_bad(int key, int rc)
{
    wf_ws_ok[key] = 0;
    wf_log("pack %s v%d: table bad (%d), shots stay plain", wf_films[key / WF_NPRINTS].code, key % WF_NPRINTS, rc);
    wf_gen_bump();
}

/* ------------------------------------------------------------------ ML/DATA/WFSTAGE.DAT (film-stage knobs, wf_stagek.h)
 * The film-stage films' two halves (tools/mk_wfstage.py): at default knobs a shot uses the pack's table as before; when a
 * knob row moves, wf_task reads the film's negative half, runs pass 1, frees it, reads the print half, runs pass 2 into
 * the spare table buffer and publishes it like a loaded table (key + knob key). An entry is taken only when WFFILMS.DAT
 * holds the very table it was made with (FNV of the .T17), so a stage pack never composes against another build's
 * tables; any read / checksum / memory failure drops the knobs (the film keeps its pack table), never the film.
 * Version 2 adds the knob data of the last four rows (struct wf_sg_kd, after the prints, its own FNV-1a); a version 1
 * pack still works, with those four rows hidden. */
#define WF_SG_PACK   "ML/DATA/WFSTAGE.DAT"
#define WF_SG_HDR    64
#define WF_SG_IENT   28
#define WF_SG_MAXE   768                         /* entries (the catalogue's chain pairs: about 700) */
#define WF_SG_MAXN   64                          /* negative halves */
#define WF_SG_MAXP   32                          /* print halves */
#define WF_SG_NOMEM_MS 3000                      /* no memory for a half this long: the knobs are dropped */
struct wf_sg_ent { uint8_t nb, pb; struct wf_sg_pair pr; };
static struct wf_sg_ent wf_sg_e[WF_SG_MAXE];
static uint16_t wf_sg_map[WF_WS_KEYS];           /* key -> entry + 1, 0 = none */
static uint32_t wf_sg_noff, wf_sg_poff, wf_sg_nfnv[WF_SG_MAXN], wf_sg_pfnv[WF_SG_MAXP];
static volatile uint8_t wf_sg_nbad[WF_SG_MAXN], wf_sg_pbad[WF_SG_MAXP];
static volatile int wf_sg_st;                    /* 0 not read, 1 read, < 0 missing (-1) / bad (-2..) / no memory (-7) */
static struct wf_sg_kd wf_sg_kd;                 /* version 2: the knob data, read with the index */
static volatile int wf_sg_kd_ok;
static int wf_sg_nomem_t0;

int wf_sg_state(void) { return wf_sg_st; }
const struct wf_sg_kd *wf_sg_kdata(void) { return wf_sg_st == 1 && wf_sg_kd_ok ? &wf_sg_kd : 0; }
int wf_sg_has(int row, int v)
{
    if (wf_sg_st != 1 || row < 0 || row >= wf_nfilms || row >= WF_WS_MAXROW || v < 0 || v >= WF_NPRINTS)
        return 0;
    int key = WF_WS_KEY(row, v), e = wf_sg_map[key];
    return e && wf_ws_ok[key] && !wf_sg_nbad[wf_sg_e[e - 1].nb] && !wf_sg_pbad[wf_sg_e[e - 1].pb];
}

static void wf_sg_index(void)
{
    uint32_t sz = 0, h = 2166136261u;
    int rc = -1, nok = 0, t0 = get_ms_clock();
    uint32_t n = 0, nn = 0, np = 0;
    void *f = 0;
    uint8_t *ix = 0;
    char *dma = __mem_malloc(WF_WS_CHUNK, WF_MEM_DMA | WF_MEM_TMP, "wf_shot.c", __LINE__);
    if (!dma)
        return;
    if (FIO_GetFileSize(WF_SG_PACK, &sz) == 0 && (f = FIO_OpenFile(WF_SG_PACK, 0)) != 0) {
        uint8_t hd[WF_SG_HDR];
        rc = wf_ws_rd(f, dma, 0, hd, WF_SG_HDR, &h, 0) ? -2 : 0;
        n = hd[6] | hd[7] << 8;
        nn = hd[8] | hd[9] << 8;
        np = hd[10] | hd[11] << 8;
        uint32_t io = wf_u32(hd + 28), no = wf_u32(hd + 32), po = wf_u32(hd + 36), dof = wf_u32(hd + 40);
        uint32_t pof = wf_u32(hd + 44), ver = hd[4] | hd[5] << 8, kof = wf_u32(hd + 56);
        uint32_t end = pof + np * sizeof(struct wf_sg_prn);
        if (!rc && (hd[0] != 'W' || hd[1] != 'F' || hd[2] != 'S' || hd[3] != 'G' || (ver != 1 && ver != 2)
                    || (hd[12] | hd[13] << 8) != WF_SG_NA || (hd[14] | hd[15] << 8) != WF_SG_NB
                    || (hd[16] | hd[17] << 8) != WF_SG_N1 || (hd[18] | hd[19] << 8) != WF_SG_NX
                    || wf_u32(hd + 20) != sizeof(struct wf_sg_neg) || wf_u32(hd + 24) != sizeof(struct wf_sg_prn)
                    || n == 0 || n > WF_SG_MAXE || nn == 0 || nn > WF_SG_MAXN || np == 0 || np > WF_SG_MAXP
                    || io != WF_SG_HDR || no != io + n * WF_SG_IENT || po != no + 4 * nn || dof < po + 4 * np
                    || (dof & 3) || pof != dof + nn * sizeof(struct wf_sg_neg)
                    || wf_u32(hd + 52) != sz || sz != (ver == 1 ? end : end + sizeof(struct wf_sg_kd))
                    || (ver == 2 && kof != end)))
            rc = -3;                             /* not our pack (format / version / size) */
        wf_sg_kd_ok = 0;
        h = 2166136261u;
        if (!rc && ver == 2 && (wf_ws_rd(f, dma, kof, (uint8_t *)&wf_sg_kd, sizeof wf_sg_kd, &h, 0) || h != wf_u32(hd + 60)))
            rc = -6;                             /* the knob data unreadable / its checksum */
        if (!rc && ver == 2)
            wf_sg_kd_ok = 1;
        if (!rc && !(ix = __mem_malloc(po + 4 * np - io, WF_MEM_TMP, "wf_shot.c", __LINE__)))
            rc = -4;
        h = 2166136261u;
        if (!rc && (wf_ws_rd(f, dma, io, ix, po + 4 * np - io, &h, 0) || h != wf_u32(hd + 48)))
            rc = -5;                             /* index unreadable / its checksum */
        if (!rc) {
            wf_sg_noff = dof;
            wf_sg_poff = pof;
            for (uint32_t i = 0; i < nn; i++)
                wf_sg_nfnv[i] = wf_u32(ix + (no - io) + 4 * i);
            for (uint32_t i = 0; i < np; i++)
                wf_sg_pfnv[i] = wf_u32(ix + (po - io) + 4 * i);
        }
        for (uint32_t i = 0; !rc && i < n; i++) {
            const uint8_t *e = ix + i * WF_SG_IENT;
            int k = wf_cat_index(e[0]), v = e[1];
            if (k < 0 || k >= WF_WS_MAXROW || v >= WF_NPRINTS || e[2] >= nn || e[3] >= np || !wf_u32(e + 20))
                continue;
            int key = WF_WS_KEY(k, v);
            const char *code = wf_films[k].code;
            int same = 1, end = 0;
            for (int c = 0; c < 8; c++) {
                char cc = end ? 0 : code[c];
                if (!cc)
                    end = 1;
                same &= e[4 + c] == (uint8_t)cc;
            }
            if (!same || wf_sg_map[key] || !wf_ws_off[key] || wf_ws_fnv[key] != wf_u32(e + 24))
                continue;                        /* id, code and the very table WFFILMS.DAT holds (and once) */
            struct wf_sg_ent *s = &wf_sg_e[nok];
            s->nb = e[2];
            s->pb = e[3];
            s->pr.fit = (int32_t)wf_u32(e + 12);
            s->pr.bk = (int32_t)wf_u32(e + 16);
            s->pr.inv = wf_u32(e + 20);
            wf_sg_map[key] = (uint16_t)(++nok);
        }
    }
    if (ix) __mem_free(ix);
    if (dma) __mem_free(dma);
    if (f) FIO_CloseFile(f);
    if (rc == -4)
        return;                                  /* no memory for the index: next poll */
    wf_sg_st = rc ? rc : 1;
    if (rc)
        wf_log("stage %s %s (%d): film-stage knob rows hidden", WF_SG_PACK, rc == -1 ? "missing" : "bad", rc);
    else
        wf_log("stage ok: %d of %d pairs match the pack (%d negatives, %d prints), index %dms", nok, (int)n, (int)nn,
               (int)np, get_ms_clock() - t0);
    wf_gen_bump();
}

/* the composed table of pack key and knob key stk into T: 0, -2 no memory now (next poll), else the half that failed
 * is marked bad (-4 negative, -5 print; a failed open drops the whole stage pack) */
static int wf_sg_make(int key, uint32_t stk, uint32_t *T)
{
    const struct wf_sg_ent *e = &wf_sg_e[wf_sg_map[key] - 1];
    struct wf_sg_knobs kn;
    uint32_t h = 2166136261u;
    int rc;
    void *mem;
    wf_sg_unkey(stk, &kn);
    const struct wf_sg_kd *kd = wf_sg_kdata();
    void *f = FIO_OpenFile(WF_SG_PACK, 0);
    char *dma = f ? __mem_malloc(WF_WS_CHUNK, WF_MEM_DMA | WF_MEM_TMP, "wf_shot.c", __LINE__) : 0;
    uint16_t *pd = dma ? __mem_malloc(WF_SG_NODES * 3 * sizeof(uint16_t), WF_MEM_TMP, "wf_shot.c", __LINE__) : 0;
    mem = pd ? __mem_malloc(sizeof(struct wf_sg_neg), WF_MEM_TMP, "wf_shot.c", __LINE__) : 0;
    rc = !f ? -1 : !mem ? -2 : 0;
    if (!rc && (wf_ws_rd(f, dma, wf_sg_noff + e->nb * sizeof(struct wf_sg_neg), mem, sizeof(struct wf_sg_neg), &h, 0)
                || h != wf_sg_nfnv[e->nb]))
        rc = -4;                                 /* negative half unreadable / its checksum */
    if (!rc)
        wf_sg_neg_pass(mem, &e->pr, &kn, kd, pd);
    if (mem) __mem_free(mem);
    mem = 0;
    if (!rc) {
        h = 2166136261u;
        mem = __mem_malloc(sizeof(struct wf_sg_prn), WF_MEM_TMP, "wf_shot.c", __LINE__);
        rc = !mem ? -2 : 0;
        if (!rc && (wf_ws_rd(f, dma, wf_sg_poff + e->pb * sizeof(struct wf_sg_prn), mem, sizeof(struct wf_sg_prn), &h, 0)
                    || h != wf_sg_pfnv[e->pb]))
            rc = -5;                             /* print half unreadable / its checksum */
        if (!rc)
            wf_sg_prn_pass(mem, &e->pr, &kn, kd, pd, (wf_films[key / WF_NPRINTS].flags & WF_F_BW) != 0, T);
    }
    if (mem) __mem_free(mem);
    if (pd) __mem_free(pd);
    if (dma) __mem_free(dma);
    if (f) FIO_CloseFile(f);
    if (rc == -2 && f && dma) {                  /* the DMA buffer alone is retried quietly; a half's memory is timed */
        if (!wf_sg_nomem_t0)
            wf_sg_nomem_t0 = get_ms_clock() | 1;
        else if (get_ms_clock() - wf_sg_nomem_t0 >= WF_SG_NOMEM_MS) {
            wf_sg_st = -7;
            wf_log("stage: no memory for a half (%d B) in %dms: film-stage knobs dropped", (int)sizeof(struct wf_sg_neg),
                   WF_SG_NOMEM_MS);
            wf_gen_bump();
        }
        return -2;
    }
    wf_sg_nomem_t0 = 0;
    if (rc == -1) {
        wf_sg_st = -1;
        wf_log("stage %s: cannot open, film-stage knob rows hidden", WF_SG_PACK);
        wf_gen_bump();
    } else if (rc == -4 || rc == -5) {
        if (rc == -4)
            wf_sg_nbad[e->nb] = 1;
        else
            wf_sg_pbad[e->pb] = 1;
        wf_log("stage %s half %d bad: its films keep their pack tables", rc == -4 ? "negative" : "print",
               rc == -4 ? e->nb : e->pb);
        wf_gen_bump();
    }
    return rc;
}

int wf_sg_halves(int row, int v, int *nb, int *pb, uint32_t *nfnv, uint32_t *pfnv)
{
    if (!wf_sg_has(row, v))
        return 0;
    const struct wf_sg_ent *e = &wf_sg_e[wf_sg_map[WF_WS_KEY(row, v)] - 1];
    *nb = e->nb;
    *pb = e->pb;
    *nfnv = wf_sg_nfnv[e->nb];
    *pfnv = wf_sg_pfnv[e->pb];
    return 1;
}

int wf_sg_read_half(int half, int idx, void *mem)
{
    if (wf_sg_st != 1 || idx < 0 || idx >= (half ? WF_SG_MAXP : WF_SG_MAXN))
        return -3;
    uint32_t sz = half ? sizeof(struct wf_sg_prn) : sizeof(struct wf_sg_neg), h = 2166136261u;
    uint32_t pos = half ? wf_sg_poff + idx * sz : wf_sg_noff + idx * sz;
    void *f = FIO_OpenFile(WF_SG_PACK, 0);
    char *dma = f ? __mem_malloc(WF_WS_CHUNK, WF_MEM_DMA | WF_MEM_TMP, "wf_shot.c", __LINE__) : 0;
    int rc = !f ? -1 : !dma ? -2 : 0;
    if (!rc && (wf_ws_rd(f, dma, pos, mem, sz, &h, 0) || h != (half ? wf_sg_pfnv[idx] : wf_sg_nfnv[idx])))
        rc = half ? -5 : -4;
    if (dma) __mem_free(dma);
    if (f) FIO_CloseFile(f);
    if (rc == -4 || rc == -5) {
        if (half)
            wf_sg_pbad[idx] = 1;
        else
            wf_sg_nbad[idx] = 1;
        wf_log("stage %s half %d bad: its films keep their pack tables", half ? "print" : "negative", idx);
        wf_gen_bump();
    }
    return rc;
}

/* the table the next shot (and the preview) uses: key + 1, 0 = none; *stk its knob key (0 = the pack's table) */
static int wf_ws_want(uint32_t *stk)
{
    struct wf_look lk;
    *stk = 0;
    if (wf_look_now(&lk) != WF_OUT_FILM || lk.row >= WF_WS_MAXROW)
        return 0;
    *stk = lk.stk;
    return WF_WS_KEY(lk.row, lk.variant) + 1;
}

/* wf_task (its loop and the 10 ms wait loops of wf_ll_poll / fx_wait): the index once, then the wanted table, else one
 * sweep step (a bad entry is found before anyone picks it) */
void wf_ws_poll(void)
{
    if (!wf_yuv_active())
        return;
    if (!wf_ws_st)
        wf_ws_index();
    if (wf_ws_st <= 0)
        return;
    if (!wf_sg_st)
        wf_sg_index();                           /* after the pack's: an entry must name a table the pack holds */
    uint32_t stk;
    int w = wf_ws_want(&stk) - 1;
    if (w >= 0 && stk && !wf_sg_has(w / WF_NPRINTS, w % WF_NPRINTS))
        return;                                  /* the knobs were just dropped: the next look has stk 0 */
    struct wf_wsbuf *p = wf_ws_pub;
    if (w >= 0 && wf_ws_ok[w] && !(p && p->key == w && p->stk == stk)) {
        struct wf_wsbuf *x = p == &wf_wsb[0] ? &wf_wsb[1] : &wf_wsb[0];
        if (x == wf_ws_hold)
            return;                              /* the worker still builds from it */
        int t0 = get_ms_clock();
        x->key = -1;
        int rc = stk ? wf_sg_make(w, stk, x->T) : wf_ws_read(w, x->T);
        if (rc == -2)
            return;                              /* no memory now: next poll */
        if (rc) {
            if (!stk)
                wf_ws_bad(w, rc);                /* (a stage failure is logged and marked by wf_sg_make) */
            return;
        }
        x->ser = ++wf_ws_serial;
        x->stk = stk;
        x->key = w;
        WF_BARRIER();
        wf_ws_pub = x;
        if (!stk)
            wf_ws_checked[w] = 1;
        wf_log(stk ? "stage %s v%d composed %dms k%x" : "pack %s v%d loaded %dms", wf_films[w / WF_NPRINTS].code,
               w % WF_NPRINTS, get_ms_clock() - t0, (int)stk);
        return;
    }
    int nk = wf_nfilms * WF_NPRINTS;
    if (nk > WF_WS_KEYS)
        nk = WF_WS_KEYS;
    for (int n = 0; n < nk; n++) {
        int i = wf_ws_sweep_i;
        wf_ws_sweep_i = i + 1 < nk ? i + 1 : 0;
        if (!wf_ws_ok[i] || wf_ws_checked[i])
            continue;
        int rc = wf_ws_read(i, 0);
        if (rc == -2)
            return;
        if (rc)
            wf_ws_bad(i, rc);
        else
            wf_ws_checked[i] = 1;
        return;
    }
}

/* worker: 10 ms asleep, parked (wf_task's waits go ahead meanwhile; nothing shared is read here) */
static void wf_park_sleep(void)
{
    wf_parked = 1;
    WF_BARRIER();
    msleep(10);
    WF_BARRIER();
    wf_parked = 0;
    WF_BARRIER();
}

/* worker: the published table of key made for knob key stk, held until the caller clears wf_ws_hold; 0 = not within
 * ~1 s / not in the pack / its knobs dropped meanwhile */
static const struct wf_wsbuf *wf_ws_take(int key, uint32_t stk)
{
    int t0 = get_ms_clock();
    for (;;) {
        const struct wf_wsbuf *b = wf_ws_pub;
        wf_ws_hold = b;
        WF_BARRIER();
        if (b && b == wf_ws_pub && b->key == key && b->stk == stk) {
            wf_ws_waited = get_ms_clock() - t0;
            return b;
        }
        wf_ws_hold = 0;
        if (get_ms_clock() - t0 >= WF_WS_WAIT_MS || wf_ws_st < 0 || (wf_ws_st && !wf_ws_ok[key])
            || (stk && !wf_sg_has(key / WF_NPRINTS, key % WF_NPRINTS))) {
            wf_ws_waited = get_ms_clock() - t0;
            return 0;
        }
        wf_park_sleep();
    }
}

/* worker: 1 = the film kernel's shot set holds (row, variant) with these build flags (built from the pack when needed);
 * a BOT uses exactly what its TOP got */
static int wf_ws_shot(int kind, int bot, int row, int v, uint32_t stk, int flags)
{
    int key = WF_WS_KEY(row, v);
    if (bot)
        return wf_half_ws && wf_ws_shot_key == key && wf_ws_shot_stk == stk;
    int use = 0;
    if (wf_film_shot_ok() && row < WF_WS_MAXROW) {
        use = wf_ws_shot_key == key && wf_ws_shot_stk == stk && wf_ws_shot_ser
              && wf_film_shot_key() == wf_ws_shot_ser && wf_film_shot_flags() == flags;
        if (!use) {
            const struct wf_wsbuf *b = wf_ws_take(key, stk);
            if (b) {
                wf_ws_shot_key = -1;
                wf_film_prepare(b->T, b->ser, flags);
                wf_ws_shot_stk = stk;
                wf_ws_shot_key = key;
                wf_ws_shot_ser = b->ser;
                WF_BARRIER();
                wf_ws_hold = 0;
                use = 1;
            }
        }
    }
    if (kind == WF_PART_TOP)
        wf_half_ws = use;
    return use;
}

/* preview (wf_pv.c, wf_task): the published table when it is the one of key (row, variant) and knob key stk, else 0 */
const uint32_t *wf_ws_table(int row, int v, uint32_t stk)
{
    const struct wf_wsbuf *p = wf_ws_pub;
    return p && row >= 0 && row < WF_WS_MAXROW && p->key == WF_WS_KEY(row, v) && p->stk == stk ? p->T : 0;
}

/* ------------------------------------------------------------------ the event ring (worker -> wf_task) */
#define WF_EV_N 32
struct wf_ev {
    uint8_t kind, status, hst, gst, mst, fxp;
    int8_t aspect;
    char evs;
    int16_t ev8;
    uint8_t llut; int8_t lei;
    uint8_t rb;                                  /* RAW develop: 0 not asked / 8-bit, 1 developed, 2 stopped part way */
    uint8_t dark;                                /* the Darkroom's frame: logged, never an EXIF entry */
    uint32_t buf, raw;
    int ms, q, h_ms, g_ms, m_ms, wait;
    struct wf_look lk;
};
static struct wf_ev wf_ev[WF_EV_N];
static volatile unsigned wf_ev_head, wf_ev_tail, wf_ev_lost, wf_ev_lost_said;
static const char *const wf_stname[WF_ST_N] = { "none", "film", "notab", "log", "lut", "nolut", "off", "nofilm",
                                               "gate", "aspect", "nostage", "rbstop" };
const char *wf_status_name(int st) { return st >= 0 && st < WF_ST_N ? wf_stname[st] : "?"; }

/* ------------------------------------------------------------------ effects around the colour pass (worker) */
static int wf_fx_st[3];                          /* halation / grain / mist: 0 not wanted, 1 ran, 2 not ready, 3 aspect */
static uint32_t wf_fx_us[3];
static int wf_fx_waited, wf_fx_pend;
static uint32_t wf_fx_shots, wf_half_seed;
#define WF_FX_WAIT_MS 2000

/* our colour pass over the request's frame, then the effects when they are ready. fx 0: the plain chunk pass.
 * Otherwise mist map, then pass 1 = mist + halation gather + colour (or colour + grain without halation), halation build,
 * pass 2 = halation apply + grain. The halation drive is gathered from the camera's words before the colour pass (clipped
 * highlights are still 255 there). NN / TOP decide (keys read once, waiting parked up to 2 s while wf_task is still to
 * publish a wanted key, films only); a BOT repeats its TOP with the same seed. */
static void wf_nop_words(uint32_t *p, int n, int arg) { (void)p; (void)n; (void)arg; }   /* RAW develop: colour done */

/* the Lab glows' light sources (11-28): a frame developed from the raw carries the develop's scene light (wf_frame
 * lit: the output luma of neutral greys a quarter stop apart); the gather reads the coloured frame, so the greys go
 * through this shot's colour pass too (the two 8-bit levels round each, mixed by its fraction). 0 = none: a camera
 * JPEG, film-lab's display levels */
static uint32_t wf_lit_w[2 * WF_LIT_N];
static uint16_t wf_lit_y[WF_LIT_N];
/* a camera JPEG's scene light as the standard curve gives it (sRGB of 0.18 x 2^(k / 4), white at 1 / 0.18 over grey =
 * 633 enc steps, nothing over it): its light sources are then the half stop under white (luma 0.86 .. 1) */
static const uint16_t wf_lit_jpeg[WF_LIT_N] = { 30117, 32641, 35354, 38270, 41404, 44773, 48394, 52286, 56470, 60967,
                                                65280, 65280, 65280, 65280, 65280, 65280, 65280, 65280, 65280, 65280,
                                                65280, 65280, 65280, 65280 };
#define WF_LIT_JCLIP 633
int wf_lab_jsrc = 1;                             /* camera JPEGs: 1 = sources by the standard curve (wf_lit_jpeg), 0 = by
                                                    film-lab's display levels (luma 0.74 .. 0.86, the bloom from 0.80) */
int wf_lab_ref = 0;                              /* where a source starts (yl_light ref): 0 = from the develop's white to the
                                                    sensor's clip, 1 = from half the develop's white to its white */
static const uint16_t *wf_lit_through(const struct wf_frame *f, wf_words_fn *fn, int arg, int *clip)
{
    const uint16_t *lt = f->lit;
    *clip = f->lit_clip;
    if (!lt) {
        if (!wf_lab_jsrc)
            return 0;
        lt = wf_lit_jpeg;
        *clip = WF_LIT_JCLIP;
    }
    if (fn == wf_nop_words)
        return lt;
    for (int k = 0; k < WF_LIT_N; k++) {
        uint32_t y0 = lt[k] >> 8, y1 = y0 < 255 ? y0 + 1 : 255;
        wf_lit_w[2 * k] = y0 << 8 | y0 << 24;
        wf_lit_w[2 * k + 1] = y1 << 8 | y1 << 24;
    }
    fn(wf_lit_w, 2 * WF_LIT_N, arg);
    for (int k = 0; k < WF_LIT_N; k++) {
        int a = (wf_lit_w[2 * k] >> 8) & 255, b = (wf_lit_w[2 * k + 1] >> 8) & 255;
        wf_lit_y[k] = (uint16_t)((a << 8) + (b - a) * (lt[k] & 255));
    }
    return wf_lit_y;
}

static void wf_colour_fx(const struct wf_frame *f, int bot, const struct wf_look *lk, wf_words_fn *fn, int arg)
{
    uint32_t *buf = wf_frame_words(f);
    int k = f->part, W = f->fw, H = f->fh, nw = wf_frame_nwords(f), ga = f->aspect < 0 ? 0 : f->aspect;
    int hk, gk, mk, fx = 0, post = lk->post;
    uint32_t seed;
    wf_fx_keys(post, &hk, &gk);
    mk = wf_fx_mkey(post);
    if (bot) {
        fx = (wf_half_h ? WF_FX_HAL : 0) | (wf_half_g ? WF_FX_GRN : 0) | (wf_half_m ? WF_FX_MST : 0);
        seed = wf_half_seed;
    } else {
        int hw = hk && wf_aspect_has_halo(ga) && k != WF_PART_BOT, t0 = get_ms_clock();
        for (; post >= WF_POST_FILM;) {          /* films only: a Log + LUT shot holds tables wf_ll_poll may free for a
                                                    parked worker; keys read unparked only */
            int wh = hw && wf_fx_hk != hk && wf_fx_coming(WF_FX_HAL, hk);
            int wg = gk && wf_fx_gk != gk && wf_fx_coming(WF_FX_GRN, gk);
            int wm = mk && wf_fx_mk != mk && wf_fx_coming(WF_FX_MST, mk);
            if (!wh && !wg && !wm)
                break;
            if (get_ms_clock() - t0 >= WF_FX_WAIT_MS) {
                wf_fx_pend = 1;
                break;
            }
            wf_park_sleep();
        }
        wf_fx_waited = get_ms_clock() - t0;
        if (hw && wf_fx_hk == hk)
            fx |= WF_FX_HAL;
        if (gk && wf_fx_gk == gk)
            fx |= WF_FX_GRN;
        if (mk && wf_fx_mk == mk) {
            wf_fx_mist_geom(W, H);
            if (wf_fx_mist_begin(k))             /* 0: a frame size mist cannot do: plain */
                fx |= WF_FX_MST;
        }
        seed = ++wf_fx_shots * 0x9E3779B1u ^ (uint32_t)f->t_post;
        if (k == WF_PART_TOP) {
            wf_half_h = (fx & WF_FX_HAL) != 0;
            wf_half_g = (fx & WF_FX_GRN) != 0;
            wf_half_m = (fx & WF_FX_MST) != 0;
            wf_half_seed = seed;
        }
    }
    wf_fx_st[0] = (fx & WF_FX_HAL) ? 1 : hk ? (!wf_aspect_has_halo(ga) ? 3 : 2) : 0;
    wf_fx_st[1] = (fx & WF_FX_GRN) ? 1 : gk ? 2 : 0;
    wf_fx_st[2] = (fx & WF_FX_MST) ? 1 : mk ? 2 : 0;
    int y0 = f->y0, wpr = f->w / 2;
    if (!fx) {
        if (fn != wf_nop_words) {
            if (!f->nseg)
                wf_chunks(buf, nw, fn, arg);
            else                                 /* a darkroom frame in pieces (wf_frame.h): each piece's rows */
                for (int s = 0; s < f->nseg; s++) {
                    int r1 = s + 1 < f->nseg ? f->seg[s + 1].y : f->h;
                    wf_chunks(f->seg[s].p, (r1 - f->seg[s].y) * wpr, fn, arg);
                }
        }
        return;
    }
    wf_fx_begin(k, fx, seed, f->devd ? f->dev_ev8 : WF_EV_LIVE);
    uint32_t th = 0, tg = 0, tm = 0, t, t2;
    int lab = (fx & WF_FX_HAL) && wf_fx_lab();  /* the Lab stage gathers the coloured frame (film-lab works on the finished
                                                   image); the WindyFilm one the camera's words before our colour pass */
    if (lab) {
        int lc;
        const uint16_t *lt = wf_lit_through(f, fn, arg, &lc);
        wf_fx_light(lt, lc, wf_lab_ref);
    }
    if (fx & WF_FX_MST) {                        /* the mist's low-res light map: every 2nd row of this request */
        t = wf_us();
        for (int r = 0, o = 0; o < nw; r++, o += wpr)
            if (!((y0 + r) & 1)) {
                const uint32_t *rp = f->nseg ? wf_frame_row(f, r) : buf + o;
                for (int c = 0; c < wpr; c += WF_CHUNK) {
                    int m = wpr - c < WF_CHUNK ? wpr - c : WF_CHUNK;
                    wf_copyw(wf_scr, rp + c, m);
                    wf_fx_mist_gather(wf_scr, m, 2 * c, y0 + r);
                }
            }
        wf_fx_mist_build(k);
        tm += wf_dt(t, wf_us());
    }
    for (int o = 0, x0 = 0, y = y0, m = 0; o < nw; o += m) {
        m = wf_seg(nw - o, x0, W);
        uint32_t *sp = f->nseg ? wf_frame_row(f, y - y0) + (x0 >> 1) : buf + o;   /* a segment never leaves its row */
        wf_copyw(wf_scr, sp, m);
        if (fx & WF_FX_MST) {                    /* the diffusion filter first: halation then sees the misted light */
            t = wf_us();
            wf_fx_mist_apply(wf_scr, m, x0, y);
            tm += wf_dt(t, wf_us());
        }
        if (fx & WF_FX_HAL) {
            if (lab)
                fn(wf_scr, m, arg);
            t = wf_us();
            wf_fx_gather(wf_scr, m, x0, y);
            th += wf_dt(t, wf_us());
            if (!lab)
                fn(wf_scr, m, arg);
        } else {
            fn(wf_scr, m, arg);
            if (fx & WF_FX_GRN) {
                t = wf_us();
                wf_fx_grain(wf_scr, m, x0, y);
                tg += wf_dt(t, wf_us());
            }
        }
        wf_copyw(sp, wf_scr, m);
        if ((x0 += 2 * m) >= W) { x0 = 0; y++; }
    }
    if (fx & WF_FX_HAL) {
        t = wf_us();
        wf_fx_build(k);
        th += wf_dt(t, wf_us());
        if (lab && wf_fx_two()) {                /* Lab halation + bloom: the halation layer of the bloomed frame, a read-only pass */
            t = wf_us();
            for (int o = 0, x0 = 0, y = y0, m = 0; o < nw; o += m) {
                m = wf_seg(nw - o, x0, W);
                wf_copyw(wf_scr, f->nseg ? wf_frame_row(f, y - y0) + (x0 >> 1) : buf + o, m);
                wf_fx_gather2(wf_scr, m, x0, y);
                if ((x0 += 2 * m) >= W) { x0 = 0; y++; }
            }
            wf_fx_build2(k);
            th += wf_dt(t, wf_us());
        }
        for (int o = 0, x0 = 0, y = y0, m = 0; o < nw; o += m) {
            m = wf_seg(nw - o, x0, W);
            uint32_t *sp = f->nseg ? wf_frame_row(f, y - y0) + (x0 >> 1) : buf + o;
            wf_copyw(wf_scr, sp, m);
            t = wf_us();
            wf_fx_apply(wf_scr, m, x0, y);
            t2 = wf_us();
            th += wf_dt(t, t2);
            if (fx & WF_FX_GRN) {
                wf_fx_grain(wf_scr, m, x0, y);
                tg += wf_dt(t2, wf_us());
            }
            wf_copyw(sp, wf_scr, m);
            if ((x0 += 2 * m) >= W) { x0 = 0; y++; }
        }
    }
    wf_fx_us[0] = th;
    wf_fx_us[1] = tg;
    wf_fx_us[2] = tm;
}

/* ------------------------------------------------------------------ the worker */
static struct wf_look wf_half_look;              /* the TOP's look, for its BOT */

static int wf_rb_res;                            /* this request's RAW develop: 0 none / 8-bit, 1 developed, 2 stopped */

/* RAW14: the develop, then the look's stage on its result (Log + LUT: effects only, plain log: nothing). 1 = handled
 * (*st set), 0 = not developed: the 8-bit path runs on Canon's frame. Films come here after their table is in. */
static int wf_rawb_run(struct wf_frame *f, int bot, struct wf_look *lk, int *llut, int *lei, int *st)
{
    int r = wf_rawb_stage(f, lk);
    if (r == 0)
        return 0;
    if (r < 0) {
        wf_rb_res = 2;
        *st = WF_ST_RBSTOP;                      /* stopped part way: no look stage on a half developed frame */
        return 1;
    }
    wf_rb_res = 1;
    switch (lk->output) {
    case WF_OUT_FILM:                            /* 2: a chain film's log table, the look is in the develop already */
        wf_colour_fx(f, bot, lk, r == 2 ? wf_nop_words : wf_film_words, 0);
        *st = WF_ST_FILM;
        break;
    case WF_OUT_LLUT:
        *llut = lk->flut;                        /* the develop's own cube (wf_rawb.c tables key) */
        *lei = lk->lei;
        wf_colour_fx(f, bot, lk, wf_nop_words, 0);
        *st = WF_ST_LLUT;
        break;
    default:
        *st = WF_ST_LOG;                         /* flat: no effects */
        break;
    }
    return 1;
}

/* one (format, output) -> stage. UYVY8: the 8-bit look; RAW14 (RAW develop on, EOS M NN): the develop first, Canon's
 * frame back to the 8-bit look when the develop cannot run (wf_rawb.c logs why). */
static int wf_dispatch(struct wf_frame *f, int bot, struct wf_look *lk, int *llut, int *lei)
{
    int raw = f->fmt == WF_FMT_RAW14, st;
    wf_rb_res = 0;
    if (f->devd) {                               /* the Darkroom developed it (wf_dark.c): the stage after B only */
        if (f->fmt != WF_FMT_UYVY8)
            return WF_ST_NOSTAGE;
        wf_rb_res = 1;
        switch (lk->output) {
        case WF_OUT_FILM:                        /* devd 2: a chain film's log table, the look is in the develop */
            if (!wf_ws_shot(f->part, bot, lk->row, lk->variant, lk->stk, lk->ftflags))
                return WF_ST_NOTAB;
            wf_colour_fx(f, bot, lk, f->devd == 2 ? wf_nop_words : wf_film_words, 0);
            return WF_ST_FILM;
        case WF_OUT_LLUT:
            *llut = lk->flut;                    /* the darkroom's develop tables hold the cube */
            *lei = lk->lei;
            wf_colour_fx(f, bot, lk, wf_nop_words, 0);
            return WF_ST_LLUT;
        case WF_OUT_LOG:
            return WF_ST_LOG;
        default:
            return lk->why == 1 ? WF_ST_NOFILM : WF_ST_OFF;
        }
    }
    if (raw)
        f->fmt = WF_FMT_UYVY8;                   /* dst holds Canon's UYVY8 frame until the develop writes it */
    else if (f->fmt != WF_FMT_UYVY8)
        return WF_ST_NOSTAGE;                    /* no stage for this input format: untouched */
    else if (f->rb_skip)
        wf_rawb_note(f, WF_RBW_CAM);             /* RAW develop on, the camera layer's gate said no */
    if (raw && lk->output != WF_OUT_FILM) {
        if (lk->output != WF_OUT_LOG && lk->output != WF_OUT_LLUT)
            wf_rawb_note(f, WF_RBW_LOOK);        /* Off: nothing to develop to */
        else if (wf_rawb_run(f, bot, lk, llut, lei, &st))
            return st;
    }
    switch (lk->output) {
    case WF_OUT_FILM:
        if (wf_ws_shot(f->part, bot, lk->row, lk->variant, lk->stk, lk->ftflags)) {
            if (raw && wf_rawb_run(f, bot, lk, llut, lei, &st))
                return st;
            wf_colour_fx(f, bot, lk, wf_film_words, 0);
            return WF_ST_FILM;
        }
        if (raw)
            wf_rawb_note(f, WF_RBW_FILMTAB);
        return WF_ST_NOTAB;                      /* no table within ~1 s, or none in the pack: untouched */
    case WF_OUT_LLUT: {
        int use = bot ? wf_half_ll == lk->curve : wf_ll_have == lk->curve;
        if (use && f->part == WF_PART_TOP)
            wf_half_ll = lk->curve;
        if (!use)
            return WF_ST_NOLUT;                  /* loading / missing / bad cube: untouched */
        *llut = wf_ll_have_lut;
        *lei = wf_ll_have_ei;
        lk->flut = (uint8_t)*llut;               /* the tables' cube is what the shot got */
        lk->lei = (int8_t)*lei;
        lk->incurve = (uint8_t)wf_ll_have_inc;
        lk->hl = (int8_t)WF_FT_HOF(wf_ll_have_hs);
        lk->sh = (int8_t)WF_FT_SHOF(wf_ll_have_hs);
        lk->paper = (uint8_t)wf_ll_have_pap;
        wf_colour_fx(f, bot, lk, wf_ll_words, (int)(uintptr_t)wf_ll_tabs);
        return WF_ST_LLUT;
    }
    case WF_OUT_LOG:
        wf_chunks(wf_frame_words(f), wf_frame_nwords(f), wf_log_words, lk->curve);
        return WF_ST_LOG;                        /* flat: no effects */
    default:
        return lk->why == 1 ? WF_ST_NOFILM : WF_ST_OFF;
    }
}

static void wf_run(void)
{
    struct wf_frame *f = &wf_req;
    int k = f->part, t0 = get_ms_clock(), llut = 0, lei = 0;
    int bot = k == WF_PART_BOT && wf_half_valid;
    struct wf_look lk;
    if (bot) {
        lk = wf_half_look;
    } else {
        wf_look_now(&lk);
        if (k == WF_PART_TOP) {
            wf_half_look = lk;
            wf_half_ll = 0;
            wf_half_h = wf_half_g = wf_half_m = 0;
            wf_half_ws = 0;
        }
    }
    wf_half_valid = k == WF_PART_TOP;
    wf_fx_st[0] = wf_fx_st[1] = wf_fx_st[2] = 0;
    wf_fx_us[0] = wf_fx_us[1] = wf_fx_us[2] = 0;
    wf_fx_waited = wf_fx_pend = wf_ws_waited = 0;
    int st = wf_dispatch(f, bot, &lk, &llut, &lei);
    if (k == WF_PART_TOP)
        wf_half_look = lk;                       /* with the cube the TOP actually got */
    wf_req_status = st;
    int t1 = get_ms_clock();
    unsigned h = wf_ev_head;
    if (h - wf_ev_tail >= WF_EV_N) { wf_ev_lost++; return; }
    struct wf_ev *e = &wf_ev[h % WF_EV_N];
    e->kind = (uint8_t)k;
    e->status = (uint8_t)st;
    e->aspect = f->aspect;
    e->buf = (uint32_t)(uintptr_t)f->data;
    e->raw = f->raw;
    e->ms = t1 - t0;
    e->q = t0 - f->t_post;
    e->hst = (uint8_t)wf_fx_st[0]; e->gst = (uint8_t)wf_fx_st[1]; e->mst = (uint8_t)wf_fx_st[2];
    e->h_ms = wf_fx_st[0] == 1 ? (int)((wf_fx_us[0] + 500) / 1000) : 0;
    e->g_ms = wf_fx_st[1] == 1 ? (int)((wf_fx_us[1] + 500) / 1000) : 0;
    e->m_ms = wf_fx_st[2] == 1 ? (int)((wf_fx_us[2] + 500) / 1000) : 0;
    e->evs = wf_fx_st[0] == 1 || wf_fx_st[2] == 1 ? (char)wf_fx_evsrc : 0;
    e->ev8 = (int16_t)(wf_fx_ev8 == WF_EV_BAD ? 0 : wf_fx_ev8);
    e->llut = (uint8_t)llut;
    e->lei = (int8_t)lei;
    e->fxp = (uint8_t)wf_fx_pend;
    e->rb = (uint8_t)wf_rb_res;
    e->dark = f->devd;
    e->wait = wf_ws_waited + wf_fx_waited;
    e->lk = lk;
    WF_BARRIER();
    wf_ev_head = h + 1;
}

static void wf_worker(void *arg)
{
    (void)arg;
    for (;;) {
        int e = take_semaphore(wf_go, 1000);
        if (e == 0) {
            wf_busy = 1;                         /* stored before the shared flags are read */
            WF_BARRIER();
            if (!wf_unloading)
                wf_run();
            else
                wf_req_status = WF_ST_NONE;
            WF_BARRIER();
            wf_busy = 0;
            give_semaphore(wf_done);
        } else if (e != DRY_TIMEOUT) {
            msleep(1000);                        /* never spin at prio 0x1C */
        }
    }
}

/* tasks alive in DryOS's table (as ML's task list counts them): its slots are few, and a full table refuses a
 * task_create (owner RAWB6 / RAWB8 boots: "worker 5", 1 of 4 and 3 of 3) */
static int wf_tasks_live(void)
{
    uint32_t a[16];                              /* the task info (0x24 bytes on the EOS M / 5D2) */
    int n = 0;
    for (int id = 1; id <= (int)task_max && id < 1024; id++)
        if (get_task_info_by_id(1, id, a) == 0)
            n++;
    return n;
}

/* wf_task, again every 500 ms while it fails (wf_main.c): the semaphores are made once, only a missing one again */
int wf_worker_start(void)
{
    static int tries;
    if (wf_worker_ok)
        return 0;
    if (!DRY_SEM(wf_lock))
        wf_lock = create_named_semaphore("wf_lock", 1);
    if (!DRY_SEM(wf_go))
        wf_go = create_named_semaphore("wf_go", 0);
    if (!DRY_SEM(wf_done))
        wf_done = create_named_semaphore("wf_done", 0);
    uint32_t tid = 1;
    if (DRY_SEM(wf_lock) && DRY_SEM(wf_go) && DRY_SEM(wf_done)) {
        tid = task_create("film_yuv", WF_WORKER_PRIO, 0x2000, (void *)wf_worker, 0);
        wf_worker_ok = DRY_OK(tid);
    }
    wf_log("worker %x prio %x sem %x %x %x, try %d, tasks %d of %d", (unsigned)tid, WF_WORKER_PRIO, (unsigned)wf_lock,
           (unsigned)wf_go, (unsigned)wf_done, ++tries, wf_tasks_live(), (int)task_max);
    return wf_worker_ok ? 0 : -1;
}

/* hook context (camera layer): never runs the look here (seconds of work on Canon's stack at Canon's priority) */
int wf_shot_run(struct wf_frame *f, int *status)
{
    if (!wf_worker_ok || wf_unloading || take_semaphore(wf_lock, 0) != 0)
        return -1;
    wf_req_live = 1;
    wf_req = *f;
    wf_req_status = WF_ST_NONE;
    if (give_semaphore(wf_go) != 0) {
        wf_req_live = 0;
        give_semaphore(wf_lock);
        return -1;
    }
    while (take_semaphore(wf_done, 0) != 0)     /* never hand the buffer back while the worker may write it */
        msleep(10);
    if (status)
        *status = wf_req_status;
    wf_req_live = 0;
    give_semaphore(wf_lock);
    return 0;
}

/* ------------------------------------------------------------------ the shot log (wf_task) */
struct wf_sp { int ms, lk, h, g, m; uint8_t hst, gst, mst, rb; };
static struct { int on, t; struct wf_sp p; struct wf_look lk; int st, ev; } wf_top;
static int wf_shot_n;
int wf_shot_pending(void) { return wf_top.on; }

static void wf_ap(char *o, int n, int *l, const char *s)
{
    for (; *s && *l < n - 1; s++)
        o[(*l)++] = *s;
    o[*l] = 0;
}
static void wf_apt(char *o, int n, int *l, int ms)          /* tenths of a second: "8.1" */
{
    unsigned t = ((unsigned)(ms < 0 ? 0 : ms) + 50) / 100;
    if (t > 16000) t = 16000;
    unsigned q = (t * 6554u) >> 16;              /* t / 10, exact for t <= 16000 */
    char b[16];
    snprintf(b, sizeof b, "%d.%d", (int)q, (int)(t - q * 10));
    wf_ap(o, n, l, b);
}

/* "shot #3 Portra 400 WS: 16.4 s = look 4.6 + mist 9.2 + halation+bloom normal 1.8 + grain 0.6 (TOP 8.1, BOT 8.3) EV12";
 * the halation stage is named by what ran in it: "halation", "bloom low", "halation+bloom strong" (Wrap: no bloom).
 * A log line keeps WF_SHOT_LINE - 1 characters: a longer one (every effect on, the halves, a long title: the 5D2's lost its EV, RAWB11
 * note) goes on two lines, cut before an effect, the halves or the EV, the second "shot #3 ... + grain 0.6 (TOP ..) EV12" */
static void wf_shot_flush(const struct wf_sp *a, const struct wf_sp *b, const struct wf_look *lk, int st, int ev)
{
    if (!WF_ST_TOUCHED(st)) {
        wf_exif_none();
        return;
    }
    static const char *const bn[WF_BLOOM_MAX + 1] = { "", "bloom low", "bloom normal", "bloom strong", "bloom lab" };
    char hn[32];
    int hh = lk->halo <= WF_HALO_MAX ? lk->halo : 0, hb = lk->bloom <= WF_BLOOM_MAX ? WF_BLOOM_RUN(hh, lk->bloom) : 0;
    hh = WF_HALO_RUN(hh, lk->bloom <= WF_BLOOM_MAX ? lk->bloom : 0);
    snprintf(hn, sizeof hn, " + %s%s%s ", hh || !hb ? hh == WF_HALO_LAB ? "halation lab" : "halation" : "", hh && hb ? "+" : "", bn[hb]);
    const char *const en[3] = { " + mist ", hn, " + grain " };
    char line[2 * WF_SHOT_LINE], title[48];
    int l = 0, cut[5], nc = 0;
    char nb[16];
    snprintf(nb, sizeof nb, "shot #%d ", ++wf_shot_n);
    line[0] = 0;
    wf_ap(line, sizeof line, &l, nb);
    wf_ap(line, sizeof line, &l, wf_look_title(lk, title, sizeof title));
    if (lk->hl || lk->sh) {
        snprintf(nb, sizeof nb, " hl%s sh%s", wf_hs_text(lk->hl), wf_hs_text(lk->sh));
        wf_ap(line, sizeof line, &l, nb);
    }
    if (lk->paper) {
        wf_ap(line, sizeof line, &l, " paper ");
        wf_ap(line, sizeof line, &l, wf_paper_name(lk->paper));
    }
    wf_ap(line, sizeof line, &l, ": ");
    wf_apt(line, sizeof line, &l, a->ms + (b ? b->ms : 0));
    wf_ap(line, sizeof line, &l, " s = look ");
    wf_apt(line, sizeof line, &l, a->lk + (b ? b->lk : 0));
    for (int e = 0; e < 3; e++) {
        int sa = e == 0 ? a->mst : e == 1 ? a->hst : a->gst, sb = !b ? 0 : e == 0 ? b->mst : e == 1 ? b->hst : b->gst;
        int ms = e == 0 ? a->m + (b ? b->m : 0) : e == 1 ? a->h + (b ? b->h : 0) : a->g + (b ? b->g : 0);
        if (!sa && !sb)
            continue;
        cut[nc++] = l;
        wf_ap(line, sizeof line, &l, en[e]);
        if (sa == 1 && (!b || sb == 1))
            wf_apt(line, sizeof line, &l, ms);
        else
            wf_ap(line, sizeof line, &l, "-");
    }
    if (b) {
        cut[nc++] = l;
        wf_ap(line, sizeof line, &l, " (TOP ");
        wf_apt(line, sizeof line, &l, a->ms);
        wf_ap(line, sizeof line, &l, ", BOT ");
        wf_apt(line, sizeof line, &l, b->ms);
        wf_ap(line, sizeof line, &l, ")");
    }
    if (ev != WF_EV_NONE) {
        cut[nc++] = l;
        snprintf(nb, sizeof nb, " EV%d", ev);
        wf_ap(line, sizeof line, &l, nb);
    }
    if (l < WF_SHOT_LINE) {
        wf_log("%s", line);
    } else {
        int c = WF_SHOT_LINE - 1, n2 = 0;        /* no cut point that fits: a hard cut */
        for (int i = nc - 1; i >= 0; i--)
            if (cut[i] > 0 && cut[i] < WF_SHOT_LINE) {
                c = cut[i];
                break;
            }
        char l2[WF_SHOT_LINE];
        snprintf(nb, sizeof nb, "shot #%d ...", wf_shot_n);
        l2[0] = 0;
        wf_ap(l2, sizeof l2, &n2, nb);
        wf_ap(l2, sizeof l2, &n2, line + c);
        line[c] = 0;
        wf_log("%s", line);
        wf_log("%s", l2);
    }
    int hr = a->hst == 1 && (!b || b->hst == 1), gr = a->gst == 1 && (!b || b->gst == 1), mr = a->mst == 1 && (!b || b->mst == 1);
    int path = a->rb || (b && b->rb) ? WF_PATH_RAW : WF_PATH_JPEG, ms = a->ms + (b ? b->ms : 0);
    wf_dev_note(lk, path, ms);                   /* owner 11-17: the develop time per path, "Last develop" on Info */
    int eh = lk->halo <= WF_HALO_MAX ? lk->halo : 0, eb = lk->bloom <= WF_BLOOM_MAX ? lk->bloom : 0;   /* what ran (wf_fx.h) */
    wf_exif_shot(lk, gr ? lk->grain : 0, hr ? WF_HALO_RUN(eh, eb) : 0, hr ? WF_BLOOM_RUN(eh, eb) : 0, mr ? lk->mist : 0, ev,
                 path, ms);
}

static void wf_shot_note(const struct wf_ev *e)
{
    struct wf_sp p;
    p.ms = e->ms; p.h = e->h_ms; p.g = e->g_ms; p.m = e->m_ms;
    p.lk = p.ms - p.h - p.g - p.m;
    if (p.lk < 0)
        p.lk = 0;
    p.hst = e->hst; p.gst = e->gst; p.mst = e->mst; p.rb = e->rb == 1;
    int ev = e->evs && e->evs != '?' ? (e->ev8 + 4) >> 3 : WF_EV_NONE;
    if (wf_top.on && e->kind != WF_PART_BOT) {   /* the TOP before this one never got its BOT */
        wf_top.on = 0;
        wf_shot_flush(&wf_top.p, 0, &wf_top.lk, wf_top.st, wf_top.ev);
    }
    if (e->kind == WF_PART_TOP) {
        wf_top.on = 1; wf_top.t = get_ms_clock(); wf_top.p = p; wf_top.lk = e->lk; wf_top.st = e->status; wf_top.ev = ev;
    } else if (e->kind == WF_PART_BOT && wf_top.on) {
        wf_top.on = 0;
        wf_shot_flush(&wf_top.p, &p, &wf_top.lk, wf_top.st, wf_top.ev);
    } else {
        wf_shot_flush(&p, 0, &e->lk, e->status, ev);
    }
}

static const char *const wf_kname[3] = { "NN", "TOP", "BOT" };
extern int wf_cam_rejects_jpeg(int *bot_rejected);   /* camera layer: new rejected calls that made a JPEG */

static void wf_report(void)
{
    while (wf_ev_tail != wf_ev_head) {
        const struct wf_ev *e = &wf_ev[wf_ev_tail % WF_EV_N];
        char fx[40], ex[40], code[40];
        int n = 0;
        fx[0] = ex[0] = 0;
        if (e->hst) n += snprintf(fx + n, sizeof fx - n, e->hst == 1 ? " h%d" : e->hst == 3 ? " har" : " h-", e->h_ms);
        if (e->gst && n < (int)sizeof fx) n += snprintf(fx + n, sizeof fx - n, e->gst == 1 ? " g%d" : " g-", e->g_ms);
        if (e->mst && n < (int)sizeof fx) n += snprintf(fx + n, sizeof fx - n, e->mst == 1 ? " m%d" : " m-", e->m_ms);
        if (e->evs == '?' && n < (int)sizeof fx) snprintf(fx + n, sizeof fx - n, " ev?");
        else if (e->evs && n < (int)sizeof fx) {
            char es[2] = { e->evs, 0 };          /* no %c: Canon's vsnprintf prints it wrong */
            snprintf(fx + n, sizeof fx - n, " ev%d%s", (e->ev8 + 4) >> 3, es);
        }
        int cl = 0;
        if (e->lk.output == WF_OUT_FILM && e->lk.row >= 0)
            cl = snprintf(code, sizeof code, " %s v%d s%d", wf_films[e->lk.row].code, e->lk.variant,
                     wf_strength_pct(e->lk.strength));
        else if (e->lk.output == WF_OUT_LLUT || e->lk.output == WF_OUT_LOG)
            cl = snprintf(code, sizeof code, " c%d%s%s", e->lk.curve, e->lk.output == WF_OUT_LLUT ? " " : "",
                     e->lk.output == WF_OUT_LLUT ? wf_flut_code[e->llut < WF_FLUT_N ? e->llut : 0] : "");
        else
            code[0] = 0;
        if ((e->lk.hl || e->lk.sh) && cl >= 0 && cl < (int)sizeof code)
            cl += snprintf(code + cl, sizeof code - cl, " hl%s sh%s", wf_hs_text(e->lk.hl), wf_hs_text(e->lk.sh));
        if (e->lk.paper && cl >= 0 && cl < (int)sizeof code)
            snprintf(code + cl, sizeof code - cl, " p%d", e->lk.paper);
        n = 0;
        if (e->rb) n += snprintf(ex + n, sizeof ex - n, e->rb == 1 ? " raw" : " raw-stop");
        if (e->fxp && n < (int)sizeof ex) n += snprintf(ex + n, sizeof ex - n, " fx pending");
        if (e->wait > 0 && n < (int)sizeof ex) snprintf(ex + n, sizeof ex - n, " w%d", e->wait);
        wf_log("yuv %s %x/%x: %s%s %dms%s q%d a%d%s", e->dark ? "DARK" : wf_kname[e->kind < 3 ? e->kind : 0],
               (unsigned)e->buf, (unsigned)e->raw, wf_status_name(e->status), code, e->ms, fx, e->q, e->aspect, ex);
        if (!e->dark)                            /* a darkroom print is no Canon JPEG: no EXIF entry, no shot count */
            wf_shot_note(e);
        WF_BARRIER();
        wf_ev_tail++;
    }
    if (wf_top.on && get_ms_clock() - wf_top.t > 4000) {   /* a TOP whose BOT never came */
        wf_top.on = 0;
        wf_shot_flush(&wf_top.p, 0, &wf_top.lk, wf_top.st, wf_top.ev);
    }
    if (wf_ev_lost != wf_ev_lost_said) {
        wf_ev_lost_said = wf_ev_lost;
        wf_log("yuv: %d results not logged (ring full)", wf_ev_lost);
    }
    int botrej = 0, nj = wf_cam_rejects_jpeg(&botrej);
    if (botrej && wf_top.on) {                   /* its BOT was rejected: the TOP goes out alone now (EXIF order) */
        wf_top.on = 0;
        wf_shot_flush(&wf_top.p, 0, &wf_top.lk, wf_top.st, wf_top.ev);
    }
    for (; nj > 0 && nj <= 8; nj--)
        wf_exif_none();                          /* a JPEG without a look: its file number counts */
}

void wf_shot_poll(void)
{
    wf_ws_poll();
    wf_report();
    wf_ll_poll();
}

void wf_shot_deinit(void)
{
    /* the worker and the hooks stay (a Canon task may be inside a hook); wf_unloading makes them return at once */
}
