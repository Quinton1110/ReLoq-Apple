/*
 * ev_bridge.c - the C layer between Swift and the speech engine. Two implementations of the same
 * ev_bridge.h interface live here, one compiled at a time:
 *
 *   #if ELOQUENCE_ENGINE   the real engine (ReLoq C) through its published interface,
 *                          include/eci.h. See "THE ENGINE SEAM" below and Engine/README.md.
 *   #else                  the STUB: a tone shaped by the same eight voice parameters, the same
 *                          prosody and the same sample rate the engine takes, so every piece of
 *                          plumbing is exercised and its effect can be measured in the audio.
 *
 * Both share the parameter mapping (ev_apply_prosody) and the range checks, so the numbers the
 * engine is eventually told are the numbers the stub was shaped by.
 *
 * Privacy: this is a screen-reader voice. Nothing here logs or stores the text it speaks.
 */

#include "ev_bridge.h"

/* The real-engine half speaks to ReLoq C (ev_bridge.h "THE ENGINE SEAM"). The openevv half this file
   also had until 2026-11-19 is not in this repository. */
#define EV_RELOQ 1

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ======================================================================
 * Shared: parameter mapping, ranges
 * ====================================================================== */

static int32_t ev_clamp(double v, int32_t lo, int32_t hi)
{
    if (!(v == v)) return lo;                      /* NaN */
    if (v < lo) return lo;
    if (v > hi) return hi;
    return (int32_t)floor(v + 0.5);
}

/* The ECI sample-rate codes 0-6 in hertz (IBM's order; ReLoq's sample_hz, openevv's ev_rateByCode). */
static const int32_t ev_rate_by_code[7] = { 8000, 11025, 22050, 16000, 32000, 44100, 48000 };

static int ev_rate_code(int32_t hz) __attribute__((unused));   /* openevv takes hertz */
static int ev_rate_code(int32_t hz)
{
    int i;
    for (i = 0; i < 7; i++) if (ev_rate_by_code[i] == hz) return i;
    return -1;
}

int ev_sample_rate_supported(int32_t hz)
{
    /* ReLoq C (and the stub): the seven rate codes; eciSetParam(eciSampleRate) refuses anything else. */
    return ev_rate_code(hz) >= 0;
}

int ev_sample_rate_native(int32_t hz)
{
    return ev_rate_code(hz) >= 0;
}

/* ReLoq C has the tone controls (ev_set_tone); openevv has none. The stub answers yes, so the tests and a
   stub build of the app see the controls. */
int ev_tone_available(void)
{
    return 1;
}

/* ReLoq C has "Shorten pauses" (ev_set_pause_mode); the stub answers yes, as for the tone controls. */
int ev_pause_mode_available(void)
{
    return 1;
}

/* Speed units per e-fold of speed, from the measurement in ev_bridge.h:
     units:    0     10    20    30    40    50    60    70    80   100   120   140   160   200   250
     factor: 0.37  0.45  0.55  0.67  0.82  1.00  1.23  1.50  1.83  2.74  4.01  5.90  9.03  16.8  21.6
   ln(2.74) / 50 = 0.0202 per unit -> 49.6 units per e-fold; the fit holds within ~7 % to 160 and the
   engine saturates above 200. */
#define EV_SPEED_UNITS_PER_EFOLD 49.6

int32_t ev_speed_units(int32_t anchor, double factor)
{
    if (!(factor > 0)) factor = 1.0;
    return ev_clamp(anchor + EV_SPEED_UNITS_PER_EFOLD * log(factor), 0, EV_SPEED_MAX);
}

/* eciPitchBaseline 0, 5 ... 100 in hertz, as the engine itself converts them (eciRealWorldUnits). */
static const double ev_pitch_table[21] = {
    40, 41, 42, 44, 46, 49, 53, 57, 63, 70, 78, 89, 102, 118, 139, 164, 196, 236, 285, 346, 422
};

double ev_pitch_hz(double dial)
{
    int i;
    double f;
    if (!(dial == dial)) dial = 0;
    if (dial <= 0) return ev_pitch_table[0];
    if (dial >= 100) return ev_pitch_table[20];
    i = (int)(dial / 5.0);
    if (i > 19) i = 19;
    f = (dial - 5.0 * i) / 5.0;
    return exp(log(ev_pitch_table[i]) + f * (log(ev_pitch_table[i + 1]) - log(ev_pitch_table[i])));
}

double ev_pitch_dial(double hz)
{
    int i;
    double lh;
    if (!(hz == hz) || hz <= ev_pitch_table[0]) return 0;
    if (hz >= ev_pitch_table[20]) return 100;
    lh = log(hz);
    for (i = 0; i < 20; i++) {
        double a = log(ev_pitch_table[i]), b = log(ev_pitch_table[i + 1]);
        if (lh <= b) return 5.0 * i + 5.0 * (lh - a) / (b - a);
    }
    return 100;
}

/* The voice's dial moved by `st` semitones in hertz, within the limits in ev_bridge.h. */
static int32_t ev_pitch_shift(int32_t dial, double st)
{
    double target;
    int32_t out;
    if (!(st == st) || st == 0) return dial;
    if (st > EV_PITCH_UP_MAX_ST) st = EV_PITCH_UP_MAX_ST;
    if (st < -EV_PITCH_DOWN_MAX_ST) st = -EV_PITCH_DOWN_MAX_ST;
    target = ev_pitch_dial(ev_pitch_hz(dial) * pow(2.0, st / 12.0));
    out = ev_clamp(target, 0, EV_DIAL_MAX);
    if (st > 0) {
        int32_t ceiling = dial > EV_PITCH_CEILING ? dial : EV_PITCH_CEILING;
        if (out > ceiling) out = ceiling;
        if (out < dial) out = dial;
    } else if (out > dial) {
        out = dial;
    }
    return out;
}

void ev_apply_prosody(const ev_voice_params *voice, const ev_prosody *p, ev_voice_params *out)
{
    ev_prosody pr = { 1.0, 0.0, 1.0, 1.0 };
    if (p) pr = *p;
    if (!(pr.speed > 0)) pr.speed = 1.0;
    if (!(pr.range > 0)) pr.range = 1.0;
    if (!(pr.volume >= 0)) pr.volume = 1.0;
    if (!(pr.pitch_st == pr.pitch_st)) pr.pitch_st = 0;

    out->gender            = ev_clamp(voice->gender, 0, 1);
    out->head_size         = ev_clamp(voice->head_size, 0, EV_DIAL_MAX);
    /* Pitch: MEASURED (ev_pitch_hz). The old mapping multiplied the DIAL by 2^(st/12), but the dial is
       exponential in hertz (about 0.63 semitones per unit above 60), so +20 % on Shelley's 81 came to
       dial 97 = +10 semitones, and anything bigger pinned the dial at 100 - the "typed text jumps all
       the way up" that was heard. Now the shift is applied in hertz on the engine's own curve.
       ⚠️ Range and volume: still first guesses (proportional in the engine's units). */
    out->pitch_baseline    = ev_pitch_shift(ev_clamp(voice->pitch_baseline, 0, EV_DIAL_MAX), pr.pitch_st);
    out->pitch_fluctuation = ev_clamp(voice->pitch_fluctuation * pr.range, 0, EV_DIAL_MAX);
    out->roughness         = ev_clamp(voice->roughness, 0, EV_DIAL_MAX);
    out->breathiness       = ev_clamp(voice->breathiness, 0, EV_DIAL_MAX);
    out->speed             = ev_speed_units(ev_clamp(voice->speed, 0, EV_SPEED_MAX), pr.speed);
    out->volume            = ev_clamp(voice->volume * pr.volume, 0, EV_DIAL_MAX);
}

double ev_effective_speed(const ev_voice_params *voice, double factor)
{
    int32_t anchor = ev_clamp(voice ? voice->speed : EV_STANDARD_SPEED, 0, EV_SPEED_MAX);
    int32_t units = ev_speed_units(anchor, factor);
    return exp((units - anchor) / EV_SPEED_UNITS_PER_EFOLD);
}

/* Does the text carry anything to say? (Never inject sample text for an empty request: DECtalk
   shipped "This is DECtalk" all over VoiceOver.) Counts letters and digits, ASCII or not. */
static int ev_speakable_chars(const char *text)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)text;
    if (!p) return 0;
    for (; *p; p++) {
        if ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p >= 0xC0)
            n++;
    }
    return n;
}

/* ======================================================================
 * Shared: the community dictionary's files and the root table (see ev_bridge.h)
 * ====================================================================== */

#include <pthread.h>
#include <errno.h>

typedef struct { const char *key; const char *val; int line; } ev_dict_pair;
typedef struct { char *buf; ev_dict_pair *pairs; int n; } ev_dict_table;

/* Splits a whole file (in `buf`, NUL-terminated, modified in place) into key/replacement pairs. Lines
   end at \n or \r; the key is everything before the first tab, trimmed; the replacement everything
   after the tabs, trimmed. Lines without a tab or with an empty half are skipped. `pairs` may be NULL
   to count only. */
static int ev_dict_split(char *buf, ev_dict_pair *pairs)
{
    int n = 0, line = 0;
    char *p = buf;
    while (*p) {
        char *start = p, *end, *tab, *k0, *k1, *v0, *v1;
        while (*p && *p != '\n' && *p != '\r') p++;
        end = p;
        while (*p == '\n' || *p == '\r') p++;
        line++;
        tab = memchr(start, '\t', (size_t)(end - start));
        if (!tab) continue;
        k0 = start; k1 = tab;
        while (k0 < k1 && (*k0 == ' ' || *k0 == '\t')) k0++;
        while (k1 > k0 && (k1[-1] == ' ' || k1[-1] == '\t')) k1--;
        v0 = tab; v1 = end;
        while (v0 < v1 && (*v0 == ' ' || *v0 == '\t')) v0++;
        while (v1 > v0 && (v1[-1] == ' ' || v1[-1] == '\t')) v1--;
        if (k0 == k1 || v0 == v1) continue;
        if (pairs) {
            *k1 = 0;
            *v1 = 0;
            pairs[n].key = k0;
            pairs[n].val = v0;
            pairs[n].line = line;
        }
        n++;
    }
    return n;
}

static char *ev_read_file(const char *path, long *size)
{
    FILE *f;
    long n;
    char *buf;
    if (!path || !*path) return NULL;
    f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0 || n > 64L * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    buf[n] = 0;
    fclose(f);
    if (size) *size = n;
    return buf;
}

int ev_dict_count_entries(const char *path)
{
    long size = 0;
    char *buf = ev_read_file(path, &size);
    int n;
    if (!buf) return -1;
    /* a NUL inside means this is not a text dictionary */
    n = (long)strlen(buf) == size ? ev_dict_split(buf, NULL) : 0;
    free(buf);
    return n;
}

static unsigned char ev_lower(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (unsigned char)(c + 32);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return (unsigned char)(c + 32);   /* Latin-1 / cp1252 capitals */
    return c;
}

static int ev_pair_cmp(const void *a, const void *b)
{
    const ev_dict_pair *x = (const ev_dict_pair *)a, *y = (const ev_dict_pair *)b;
    int c = strcmp(x->key, y->key);
    return c ? c : (x->line - y->line);
}

static void ev_dict_table_free(ev_dict_table *t)
{
    if (!t) return;
    free(t->pairs);
    free(t->buf);
    free(t);
}

/* How a table's keys are kept. */
#define EV_KEYS_LOWER     0   /* lower-cased (the root file: the engine matches roots in any case) */
#define EV_KEYS_MULTICASE 1   /* lower-cased, and only keys the file lists in several capitalisations */
#define EV_KEYS_EXACT     2   /* as written (main and abbreviations: the engine matches them exactly) */

/* A dictionary file as a sorted table; of two entries with one key the later line wins, as it does in
   the engine's own table (hashInsertString puts the later one first). */
static ev_dict_table *ev_dict_table_load(const char *path, int keys)
{
    const int multicase_only = keys == EV_KEYS_MULTICASE;
    ev_dict_table *t;
    int n, i, o;
    long size = 0;
    char *buf = ev_read_file(path, &size);
    if (!buf) return NULL;
    if ((long)strlen(buf) != size) { free(buf); return NULL; }
    t = (ev_dict_table *)calloc(1, sizeof *t);
    if (!t) { free(buf); return NULL; }
    t->buf = buf;
    {
        /* count on a copy: the split writes NULs */
        char *copy = (char *)malloc((size_t)size + 1);
        if (!copy) { ev_dict_table_free(t); return NULL; }
        memcpy(copy, buf, (size_t)size + 1);
        n = ev_dict_split(copy, NULL);
        free(copy);
    }
    if (n <= 0) { ev_dict_table_free(t); return NULL; }
    t->pairs = (ev_dict_pair *)malloc(sizeof(ev_dict_pair) * (size_t)n);
    if (!t->pairs) { ev_dict_table_free(t); return NULL; }
    n = ev_dict_split(buf, t->pairs);
    for (i = 0; keys != EV_KEYS_EXACT && i < n; i++) {
        unsigned char *k = (unsigned char *)t->pairs[i].key;
        for (; *k; k++) *k = ev_lower(*k);
    }
    qsort(t->pairs, (size_t)n, sizeof(ev_dict_pair), ev_pair_cmp);
    for (i = 0, o = 0; i < n; i++) {
        /* multicase_only: keep a key only when the file lists it in more than one spelling (as it does
           "ios", "IOS" and "Ios"), i.e. the authors meant it for every capitalisation */
        if (multicase_only) {
            int first = i, last = i;
            while (first > 0 && strcmp(t->pairs[first - 1].key, t->pairs[i].key) == 0) first--;
            while (last + 1 < n && strcmp(t->pairs[last + 1].key, t->pairs[i].key) == 0) last++;
            if (first == last) continue;
        }
        if (i + 1 < n && strcmp(t->pairs[i].key, t->pairs[i + 1].key) == 0) continue;   /* keep the last */
        t->pairs[o++] = t->pairs[i];
    }
    t->n = o;
    return t;
}

static const char *ev_dict_table_find(const ev_dict_table *t, const char *key)
{
    int lo = 0, hi;
    if (!t) return NULL;
    hi = t->n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(t->pairs[mid].key, key);
        if (c == 0) return t->pairs[mid].val;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

#define EV_DICT_PATH_MAX 240
static pthread_mutex_t ev_dict_lock = PTHREAD_MUTEX_INITIALIZER;
static int  ev_dict_gen = 0;                 /* bumped whenever any configuration changes */

/* One language's dictionaries (ev_bridge.h "LANGUAGES"). Every function below reaches the fields of
   `ev_cur`, the slot of the language in hand, which is only chosen and only read with ev_dict_lock
   held; the names are kept from when there was one language. */
/* ---- ONE ENGLISH DICTIONARY FOR BOTH DIALECTS (ev_bridge.h "UK ENGLISH AND THE US FILES") ----
   UK English has no community files of its own (no project publishes ENG*.dic), so it is given the US ones, and
   every entry is adapted on the way in. Measured with ReLoq C 2026-11-22: the two dialects share the phoneme
   symbols, and the UK engine takes all of the US files' symbols but two - the flap F and the glottal stop ? -
   which make it read the whole `[...] annotation out as text ("backquote left bracket ...") in a whole-word entry
   (a root entry it ignores). It drops a post-vocalic r itself ("kar" -> "ka"); an unstressed R (the -er of
   "father", US `[.1fa.0DR]) it would say with its long NURSE vowel, where UK English has a schwa. So: an entry with
   F or ? in an annotation is left out (the engine's own UK reading stays, as before), an unstressed R becomes x,
   and anything else - respellings, the abbreviations, "iphone" `[.1Y.2fon] - goes in as it is. */
static int ev_lang_adapts_us_entries(int32_t lang) { return lang == EV_LANG_ENGB; }

/* In place (the result is never longer): 1 = keep, 0 = leave the entry out. */
static int ev_uk_adapt_inplace(char *v)
{
    char *p = v;
    while ((p = strstr(p, "`[")) != NULL) {
        char stress = '1';                     /* no stress mark yet: treat as stressed (keeps R) */
        for (p += 2; *p && *p != ']'; p++) {
            if (*p == '.' && p[1] >= '0' && p[1] <= '3') stress = p[1];
            else if (*p == 'F' || *p == '?') return 0;
            else if (*p == 'R' && stress == '0') *p = 'x';
        }
    }
    return 1;
}

int ev_dict_adapt_value(int32_t lang, const char *in, char *out, int room)
{
    size_t n;
    if (!in || !out || room <= 0) return -1;
    n = strlen(in);
    if ((int)n >= room) return -1;
    memcpy(out, in, n + 1);
    if (!ev_lang_adapts_us_entries(lang)) return 1;
    if (!ev_uk_adapt_inplace(out)) { out[0] = 0; return 0; }
    return 1;
}

/* A loaded table, adapted for the slot's language (nothing happens for any other language). */
static void ev_dict_table_adapt(ev_dict_table *t, int32_t lang)
{
    int i, o;
    if (!t || !ev_lang_adapts_us_entries(lang)) return;
    for (i = 0, o = 0; i < t->n; i++)
        if (ev_uk_adapt_inplace((char *)t->pairs[i].val)) t->pairs[o++] = t->pairs[i];
    t->n = o;
}

#include <unistd.h>   /* confstr, getpid */

/* The adapted copy of a main or abbreviation file for a language that needs one (UK English), in this process's
   temporary folder: <tmp>/reloq-dict-<lang>-<kind>.dic, written whole then renamed into place. Returns 0 and the
   path, or -1 (no copy: the language does not adapt, the file does not read, or the folder cannot be written). */
static int ev_dict_write_adapted(int32_t lang, const char *src, const char *kind, char *out, size_t room)
{
    char dir[1024], tmp[1100];
    ev_dict_table *t;
    FILE *f;
    int i;
    size_t k = 0;
    out[0] = 0;
    if (!ev_lang_adapts_us_entries(lang) || !src[0]) return -1;
#if defined(__APPLE__)
    k = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof dir);
#endif
    if (k == 0 || k > sizeof dir) {
        const char *e = getenv("TMPDIR");
        snprintf(dir, sizeof dir, "%s", e && e[0] ? e : "/tmp");
    }
    snprintf(out, room, "%s%sreloq-dict-%x-%s.dic", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", (unsigned)lang, kind);
    if (strlen(out) >= EV_DICT_PATH_MAX) { out[0] = 0; return -1; }
    t = ev_dict_table_load(src, EV_KEYS_EXACT);
    if (!t) { out[0] = 0; return -1; }
    ev_dict_table_adapt(t, lang);
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", out, (int)getpid());
    f = fopen(tmp, "wb");
    if (!f) { ev_dict_table_free(t); out[0] = 0; return -1; }
    for (i = 0; i < t->n; i++) fprintf(f, "%s\t%s\n", t->pairs[i].key, t->pairs[i].val);
    ev_dict_table_free(t);
    if (fclose(f) != 0 || rename(tmp, out) != 0) { remove(tmp); out[0] = 0; return -1; }
    return 0;
}

typedef struct ev_dict_slot {
    char path[3][1024];                       /* community main, root, abbr; "" = off */
    ev_dict_table *root_table;
    ev_dict_table *main_ci_table;             /* main-file words listed in several capitalisations */
    char user_path[3][1024];                  /* the user's own main, root, abbr; "" = none */
    long long user_sig[3];                    /* size ^ mtime ^ inode when last read */
    ev_dict_table *user_main;                 /* exact keys: what goes into the engine */
    ev_dict_table *user_main_ci;              /* the same, lower-cased: for other capitalisations */
    ev_dict_table *user_root;                 /* lower-cased, like the community root table */
    ev_dict_table *user_abbr;                 /* exact keys */
    char skip[128];                           /* a word left out for one utterance (Listen); "" = none */
    int  community_off;                       /* the community files left out for one utterance */
    /* UK English (ev_lang_adapts_us_entries): the community main and abbreviation files, adapted, written to this
       process's temporary folder and loaded from there (eciLoadDict; handing ~1,200 entries over one by one with
       eciUpdateDict took ReLoq C ~120 ms EACH, measured 2026-11-22). "" for every other language. */
    char adapted[3][1024];
} ev_dict_slot;

/* This build's languages (ev_bridge.h "LANGUAGES"); US English first, always. */
static const int32_t ev_lang_ids[] = {
#if   ELOQUENCE_ENGINE
    /* ReLoq C's fourteen (eci_languages less Taiwan Mandarin, which is the same module) */
    0x10000, 0x10001, 0x20000, 0x20001, 0x30000, 0x30001, 0x40000, 0x50000,
    0x60000, 0x70000, 0x80000, 0x90000, 0xa0000, 0x120000,
#else
    /* the stub: every language either engine has */
    0x10000, 0x10001, 0x20000, 0x20001, 0x30000, 0x30001, 0x40000, 0x50000,
    0x60000, 0x70000, 0x80000, 0x90000, 0xa0000, 0x110000, 0x120000,
#endif
};
#define EV_LANG_COUNT ((int)(sizeof ev_lang_ids / sizeof ev_lang_ids[0]))
typedef char ev_lang_room_check[EV_LANG_COUNT <= EV_LANGS ? 1 : -1];
static ev_dict_slot ev_slots[EV_LANGS];
static ev_dict_slot *ev_cur = &ev_slots[0];

int ev_lang_index(int32_t eci_lang)
{
    int i;
    for (i = 0; i < EV_LANG_COUNT; i++) if (ev_lang_ids[i] == eci_lang) return i;
    return -1;
}

int ev_lang_count(void) { return EV_LANG_COUNT; }

static ev_dict_slot *ev_slot(int32_t eci_lang)
{
    int i = ev_lang_index(eci_lang);
    return i < 0 ? NULL : &ev_slots[i];
}

#define ev_dict_path      (ev_cur->path)
#define ev_root_table     (ev_cur->root_table)
#define ev_main_ci_table  (ev_cur->main_ci_table)
#define ev_user_path      (ev_cur->user_path)
#define ev_user_sig       (ev_cur->user_sig)
#define ev_user_main      (ev_cur->user_main)
#define ev_user_main_ci   (ev_cur->user_main_ci)
#define ev_user_root      (ev_cur->user_root)
#define ev_user_abbr      (ev_cur->user_abbr)

int ev_dict_configure(const char *main_path, const char *root_path, const char *abbr_path)
{
    return ev_dict_configure_lang(EV_LANG_ENUS, main_path, root_path, abbr_path);
}

int ev_dict_configure_lang(int32_t lang, const char *main_path, const char *root_path, const char *abbr_path)
{
    const char *want[3];
    int i, changed = 0;
    ev_dict_slot *slot = ev_slot(lang);
    if (!slot) return -1;
    want[0] = main_path ? main_path : "";
    want[1] = root_path ? root_path : "";
    want[2] = abbr_path ? abbr_path : "";
    pthread_mutex_lock(&ev_dict_lock);
    ev_cur = slot;
    for (i = 0; i < 3; i++) {
        /* the engine copies a dictionary's name into 264 bytes (src/eci/dict/eci_usrdct.c): a longer
           path would overrun it, so it is refused here */
        if (strlen(want[i]) >= EV_DICT_PATH_MAX) want[i] = "";
        if (strcmp(ev_dict_path[i], want[i]) != 0) changed |= 1 << i;
    }
    if (changed) {
        for (i = 0; i < 3; i++) {
            strncpy(ev_dict_path[i], want[i], sizeof ev_dict_path[i] - 1);
            ev_dict_path[i][sizeof ev_dict_path[i] - 1] = 0;
        }
        if (changed & 2) {
            ev_dict_table_free(ev_root_table);
            ev_root_table = ev_dict_path[1][0] ? ev_dict_table_load(ev_dict_path[1], EV_KEYS_LOWER) : NULL;
            ev_dict_table_adapt(ev_root_table, lang);
        }
        if (changed & 1) {
            ev_dict_table_free(ev_main_ci_table);
            ev_main_ci_table = ev_dict_path[0][0] ? ev_dict_table_load(ev_dict_path[0], EV_KEYS_MULTICASE) : NULL;
            ev_dict_table_adapt(ev_main_ci_table, lang);
            ev_dict_write_adapted(lang, ev_dict_path[0], "main", slot->adapted[0], sizeof slot->adapted[0]);
        }
        if (changed & 4)
            ev_dict_write_adapted(lang, ev_dict_path[2], "abbr", slot->adapted[2], sizeof slot->adapted[2]);
        ev_dict_gen++;
    }
    pthread_mutex_unlock(&ev_dict_lock);
    return 0;
}

/* ---- the user's own entries (ev_bridge.h "THE USER'S OWN ENTRIES") ---- */

#include <sys/stat.h>

static int sig_ok(long long sig) { return sig != -1; }

static long long ev_file_sig(const char *path)
{
    struct stat st;
    if (!path[0] || stat(path, &st) != 0) return -1;
#if defined(__APPLE__)
    return (long long)st.st_size * 1000003LL ^ ((long long)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec)
           ^ (long long)st.st_ino * 7919LL;
#else
    return (long long)st.st_size * 1000003LL ^ ((long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec)
           ^ (long long)st.st_ino * 7919LL;
#endif
}

int ev_dict_configure_user(const char *main_path, const char *root_path, const char *abbr_path)
{
    return ev_dict_configure_user_lang(EV_LANG_ENUS, main_path, root_path, abbr_path);
}

int ev_dict_configure_user_lang(int32_t lang, const char *main_path, const char *root_path, const char *abbr_path)
{
    const char *want[3];
    int i, changed = 0;
    ev_dict_slot *slot = ev_slot(lang);
    if (!slot) return -1;
    want[0] = main_path ? main_path : "";
    want[1] = root_path ? root_path : "";
    want[2] = abbr_path ? abbr_path : "";
    pthread_mutex_lock(&ev_dict_lock);
    ev_cur = slot;
    for (i = 0; i < 3; i++) {
        long long sig;
        if (strlen(want[i]) >= sizeof ev_user_path[i]) want[i] = "";
        sig = ev_file_sig(want[i]);
        if (strcmp(ev_user_path[i], want[i]) != 0 || sig != ev_user_sig[i]) {
            changed |= 1 << i;
            strncpy(ev_user_path[i], want[i], sizeof ev_user_path[i] - 1);
            ev_user_path[i][sizeof ev_user_path[i] - 1] = 0;
            ev_user_sig[i] = sig;
        }
    }
    if (changed & 1) {
        ev_dict_table_free(ev_user_main);
        ev_dict_table_free(ev_user_main_ci);
        ev_user_main = sig_ok(ev_user_sig[0]) ? ev_dict_table_load(ev_user_path[0], EV_KEYS_EXACT) : NULL;
        ev_user_main_ci = sig_ok(ev_user_sig[0]) ? ev_dict_table_load(ev_user_path[0], EV_KEYS_LOWER) : NULL;
    }
    if (changed & 2) {
        ev_dict_table_free(ev_user_root);
        ev_user_root = sig_ok(ev_user_sig[1]) ? ev_dict_table_load(ev_user_path[1], EV_KEYS_LOWER) : NULL;
    }
    if (changed & 4) {
        ev_dict_table_free(ev_user_abbr);
        ev_user_abbr = sig_ok(ev_user_sig[2]) ? ev_dict_table_load(ev_user_path[2], EV_KEYS_EXACT) : NULL;
    }
    if (changed) ev_dict_gen++;
    pthread_mutex_unlock(&ev_dict_lock);
    return 0;
}

int ev_dict_user_entries(void) { return ev_dict_user_entries_lang(EV_LANG_ENUS); }

int ev_dict_user_entries_lang(int32_t lang)
{
    int n;
    ev_dict_slot *slot = ev_slot(lang);
    if (!slot) return 0;
    pthread_mutex_lock(&ev_dict_lock);
    ev_cur = slot;
    n = (ev_user_main ? ev_user_main->n : 0) + (ev_user_root ? ev_user_root->n : 0) + (ev_user_abbr ? ev_user_abbr->n : 0);
    pthread_mutex_unlock(&ev_dict_lock);
    return n;
}

/* Whether `key` (lower-cased) is the word left out for one utterance. Lock held. */
static int ev_skipped(const char *key)
{
    size_t i;
    if (!ev_cur->skip[0]) return 0;
    for (i = 0; ev_cur->skip[i] && key[i]; i++)
        if (ev_lower((unsigned char)ev_cur->skip[i]) != (unsigned char)key[i]) return 0;
    return ev_cur->skip[i] == 0 && key[i] == 0;
}

/* A root key's reading: the user's own entry first, then the community file's. Lock held. */
static const char *ev_root_value(const char *key)
{
    const char *v = ev_skipped(key) ? NULL : ev_dict_table_find(ev_user_root, key);
    if (v) return v;
    return ev_cur->community_off ? NULL : ev_dict_table_find(ev_root_table, key);
}

int ev_dict_set_listen(int32_t lang, const char *skip_word, int community_off)
{
    ev_dict_slot *slot = ev_slot(lang);
    char want[128];
    if (!slot) return -1;
    snprintf(want, sizeof want, "%s", skip_word ? skip_word : "");
    pthread_mutex_lock(&ev_dict_lock);
    if (strcmp(slot->skip, want) != 0 || slot->community_off != (community_off ? 1 : 0)) {
        strcpy(slot->skip, want);
        slot->community_off = community_off ? 1 : 0;
        ev_dict_gen++;
    }
    pthread_mutex_unlock(&ev_dict_lock);
    return 0;
}

int ev_dict_root_entries(void)
{
    int n;
    pthread_mutex_lock(&ev_dict_lock);
    ev_cur = &ev_slots[0];
    n = ev_root_table ? ev_root_table->n : 0;
    pthread_mutex_unlock(&ev_dict_lock);
    return n;
}

/* The root keys worth looking up for one word (already lower-cased): the word and its plain stems.
   Calls `fn` for each; stops early when it answers non-zero. */
static void ev_word_candidates(const char *w, int (*fn)(const char *key, void *user), void *user)
{
    static const struct { const char *suffix; const char *add; } rules[] = {
        { "'s", "" }, { "s'", "" }, { "ies", "y" }, { "es", "" }, { "s", "" }, { "ied", "y" },
        { "ed", "" }, { "ed", "e" }, { "ing", "" }, { "ing", "e" }, { "ers", "" }, { "er", "" },
        { "est", "" }, { "ly", "" },
    };
    char buf[128];
    size_t n = strlen(w), i;
    if (n == 0 || n >= sizeof buf) return;
    if (fn(w, user)) return;
    for (i = 0; i < sizeof rules / sizeof rules[0]; i++) {
        size_t sl = strlen(rules[i].suffix), al = strlen(rules[i].add);
        if (n <= sl + 1 || strcmp(w + n - sl, rules[i].suffix) != 0) continue;
        memcpy(buf, w, n - sl);
        memcpy(buf + n - sl, rules[i].add, al + 1);
        fn(buf, user);
    }
}

/* Every word of `text` (bytes, as the engine gets them): runs of letters, with apostrophes inside. */
static void ev_each_word(const char *text, int (*fn)(const char *key, void *user), void *user)
{
    const unsigned char *p = (const unsigned char *)text;
    char w[128];
    while (*p) {
        size_t n = 0;
        int letter = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p >= 0xC0;
        if (!letter) { p++; continue; }
        while (*p) {
            int l = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p >= 0xC0;
            if (!l && !(*p == '\'' && ((p[1] >= 'A' && p[1] <= 'Z') || (p[1] >= 'a' && p[1] <= 'z')))) break;
            if (n + 1 < sizeof w) w[n++] = (char)ev_lower(*p);
            p++;
        }
        w[n] = 0;
        if (n > 1 && n + 1 < sizeof w) ev_word_candidates(w, fn, user);
    }
}

/* Every word of `text` exactly as written (letters only, no stems): for the main file's
   capitalisation fallback. */
static void ev_each_word_as_written(const char *text, int (*fn)(const char *word, void *user), void *user)
{
    const unsigned char *p = (const unsigned char *)text;
    char w[128];
    while (*p) {
        size_t n = 0;
        int letter = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p >= 0xC0;
        if (!letter) { p++; continue; }
        while (*p && ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p >= 0xC0)) {
            if (n + 1 < sizeof w) w[n++] = (char)*p;
            p++;
        }
        w[n] = 0;
        if (n > 1 && n + 1 < sizeof w) fn(w, user);
    }
}

/* Eloquence takes BYTES, not UTF-8 (docs/quirks.md "Text is bytes, not UTF-8"). First pass: fold
   the Latin-1 range to single bytes, the usual typographic characters to ASCII, everything else
   to a space. Invisible FORMAT characters are dropped outright, not turned into a space: WhatsApp's
   rows in VoiceOver glue a U+200E LEFT-TO-RIGHT MARK to the front of names ("\u200eMaybe Zoe"),
   and a zero-width space, joiner or soft hyphen INSIDE a word would otherwise split it in two
   ("hel\u00adlo" is "hel lo" to the engine, and to Apple's 6.1 too - measured 2026-09-24). The
   engine never sees these: none of them has a Windows-1252 byte but the soft hyphen, 0xAD.
   ⚠️ A proper sanitizer (ClassicVoices' cv_sanitize is the model) is still to come. */
static int ev_is_format_char(uint32_t cp)
{
    return cp == 0x00AD                      /* soft hyphen */
        || cp == 0x034F                      /* combining grapheme joiner */
        || cp == 0x061C                      /* arabic letter mark */
        || cp == 0x180E                      /* mongolian vowel separator */
        || (cp >= 0x200B && cp <= 0x200F)    /* zero-width space, non-joiner, joiner, LRM, RLM */
        || (cp >= 0x202A && cp <= 0x202E)    /* bidi embeddings and overrides */
        || (cp >= 0x2060 && cp <= 0x2064)    /* word joiner, invisible operators */
        || (cp >= 0x2066 && cp <= 0x206F)    /* bidi isolates, deprecated format controls */
        || cp == 0xFEFF;                     /* zero-width no-break space / byte order mark */
}

/* Windows-1252's own characters in 0x80-0x9F (the bytes the engine reads as the euro sign, a bullet,
   the French oe ligature ... - measured on the Mac against Apple 6.1: "5 \x80" is "five euros" in
   both). The quotes and dashes are left to their ASCII forms above, which English's punctuation rules
   read best, and the bullet (0x95) stays a space as it always was: the engine would say "bullet" for
   every list item VoiceOver reads. */
static int ev_cp1252_high(uint32_t cp)
{
    static const struct { uint16_t cp; unsigned char b; } t[] = {
        { 0x20AC, 0x80 }, { 0x201A, 0x82 }, { 0x0192, 0x83 }, { 0x201E, 0x84 }, { 0x2020, 0x86 },
        { 0x2021, 0x87 }, { 0x02C6, 0x88 }, { 0x2030, 0x89 }, { 0x0160, 0x8A }, { 0x2039, 0x8B },
        { 0x0152, 0x8C }, { 0x017D, 0x8E }, { 0x02DC, 0x98 }, { 0x2122, 0x99 },
        { 0x0161, 0x9A }, { 0x203A, 0x9B }, { 0x0153, 0x9C }, { 0x017E, 0x9E }, { 0x0178, 0x9F },
    };
    size_t i;
    for (i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i].cp == cp) return t[i].b;
    return -1;
}

/* One UTF-8 character at s[i] (n bytes in all): its code point and length; a malformed byte is ' ', 1. */
static uint32_t ev_utf8_at(const char *s, size_t n, size_t i, int *len)
{
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) { *len = 1; return c; }
    if ((c & 0xE0) == 0xC0 && i + 1 < n) { *len = 2; return ((c & 0x1F) << 6) | (s[i + 1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && i + 2 < n) { *len = 3; return ((c & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && i + 3 < n) { *len = 4; return ((c & 0x07) << 18) | ((s[i + 1] & 0x3F) << 12) | ((s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F); }
    *len = 1;
    return ' ';
}

/* U+F8FF, the Apple logo (Apple's private use area): "Pay", "Pay with  Pay", "Watch".
   VoiceOver names it only when it reads a single character; in running text the character itself reaches
   the engine, which has no reading for it and drops it ("pay with pay"). It is said as the word "Apple",
   in every language (a name), with a space added only where it would otherwise run into a word, so
   "Pay" is "Apple Pay", "with  Pay" stays single-spaced, and "" is "Apple Apple". */
#define EV_APPLE_LOGO 0xF8FFu
#define EV_APPLE_WORD "Apple"
#define EV_APPLE_ROOM 6        /* the most a logo's 3 UTF-8 bytes grow by: "Apple" plus a space each side */

/* Could this character join a word (so "Apple" needs a space between them)? Letters and digits, ASCII or
   not; not spaces, punctuation, symbols or the invisible format characters. */
static int ev_wordish(uint32_t cp)
{
    if (cp < 0x80) return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
    if (cp < 0xC0 || cp == 0xD7 || cp == 0xF7) return 0;        /* Latin-1 punctuation, symbols, NBSP */
    if (cp >= 0x2000 && cp <= 0x2BFF) return 0;                 /* general punctuation ... arrows, symbols */
    if (cp >= 0x3000 && cp <= 0x303F) return 0;                 /* CJK punctuation */
    return !ev_is_format_char(cp);
}

static size_t ev_apple_logos(const char *s)
{
    size_t k = 0;
    const char *p = s;
    while ((p = strstr(p, "\xef\xa3\xbf")) != NULL) { k++; p += 3; }
    return k;
}

/* Writes the logo's word at out[o]; `prev` is the previous character of the input (0 at the start, format
   characters skipped), utf8[next] the one after the logo. Returns the new length. */
static size_t ev_put_apple(char *out, size_t o, uint32_t prev, const char *utf8, size_t n, size_t next)
{
    if (prev == EV_APPLE_LOGO || ev_wordish(prev)) out[o++] = ' ';
    memcpy(out + o, EV_APPLE_WORD, sizeof EV_APPLE_WORD - 1);
    o += sizeof EV_APPLE_WORD - 1;
    while (next < n) {              /* the next visible character: a format character between changes nothing */
        int len;
        uint32_t cp = ev_utf8_at(utf8, n, next, &len);
        if (ev_is_format_char(cp)) { next += (size_t)len; continue; }
        if (cp != EV_APPLE_LOGO && ev_wordish(cp)) out[o++] = ' ';   /* a second logo adds its own space */
        break;
    }
    return o;
}

/* The Western European languages: UTF-8 folded to Windows-1252 bytes. */
static char *ev_text_to_bytes(const char *utf8)
{
    size_t n = strlen(utf8);
    char *out = (char *)malloc(n + EV_APPLE_ROOM * ev_apple_logos(utf8) + 1);
    size_t i = 0, o = 0;
    uint32_t prev = 0;
    if (!out) return NULL;
    while (i < n) {
        int len, hb;
        uint32_t cp = ev_utf8_at(utf8, n, i, &len);
        i += (size_t)len;
        if (ev_is_format_char(cp)) continue;
        if (cp == EV_APPLE_LOGO) { o = ev_put_apple(out, o, prev, utf8, n, i); prev = cp; continue; }
        prev = cp;
        if (cp < 0x80) out[o++] = (char)cp;
        else if (cp >= 0xA0 && cp <= 0xFF) out[o++] = (char)cp;          /* Latin-1 */
        else if (cp == 0x2018 || cp == 0x2019) out[o++] = '\'';
        else if (cp == 0x201C || cp == 0x201D) out[o++] = '"';
        else if (cp == 0x2013 || cp == 0x2014) out[o++] = '-';
        else if (cp == 0x2026) { out[o++] = '.'; out[o++] = '.'; out[o++] = '.'; }
        else if ((hb = ev_cp1252_high(cp)) >= 0) out[o++] = (char)hb;
        else out[o++] = ' ';
    }
    out[o] = 0;
    return out;
}

/* Text the engine takes as UTF-8 (ev_lang_takes_utf8): only the invisible format characters come out. */
static char *ev_text_utf8_clean(const char *utf8)
{
    size_t n = strlen(utf8);
    char *out = (char *)malloc(n + EV_APPLE_ROOM * ev_apple_logos(utf8) + 1);
    size_t i = 0, o = 0;
    uint32_t prev = 0;
    if (!out) return NULL;
    while (i < n) {
        int len;
        uint32_t cp = ev_utf8_at(utf8, n, i, &len);
        if (cp == EV_APPLE_LOGO) o = ev_put_apple(out, o, prev, utf8, n, i + (size_t)len);
        else if (!ev_is_format_char(cp)) { memcpy(out + o, utf8 + i, (size_t)len); o += (size_t)len; }
        if (!ev_is_format_char(cp)) prev = cp;
        i += (size_t)len;
    }
    out[o] = 0;
    return out;
}

/* The pre-pass can be turned off for comparisons on the Mac: never by the app. */
static int ev_prepass_off = 0;
void ev_set_text_prepass(int on) { ev_prepass_off = on ? 0 : 1; }

/* "Enable backquote voice tags" (NVDA's IBMTTS driver's option, same default: OFF). Process-wide; the
   app's switch reaches it through configureEngine() before every request. */
static volatile int ev_voice_tags_on = 0;

void ev_set_voice_tags(int on) { ev_voice_tags_on = on ? 1 : 0; }
int ev_voice_tags(void) { return ev_voice_tags_on; }

/* The text as the engine gets it: folded to bytes, and - unless voice tags are on - every backtick made
   a space, exactly as NVDA's driver does it (`text.replace(b'`', b' ')` after encoding, so a character
   that folded to a backtick is caught too). With tags off a stray backtick can neither start an
   annotation nor be read out as "backquote". */
/* Whether the engine is handed this language's text as UTF-8 (ev_bridge.h "LANGUAGES"). */
static int ev_lang_takes_utf8(int32_t lang)
{
#if defined(EV_RELOQ_LATIN_UTF8) && EV_RELOQ_LATIN_UTF8
    /* Mac comparison builds only: every language as UTF-8, the way ReLoq's NVDA and Android hosts send it. */
    (void)lang;
    return 1;
#else
    /* ReLoq C: the scripts Windows-1252 cannot hold go in as UTF-8 (eciAddTextUtf8); the Latin-script
       ones stay Windows-1252 bytes through eciAddText, so the dictionaries (cp1252 files, matched on
       these bytes) work exactly as with IBM's engine. */
    return lang == EV_LANG_ZHCN || lang == EV_LANG_JAJP || lang == EV_LANG_KOKR || lang == EV_LANG_ELGR
        || lang == EV_LANG_PLPL;
#endif
}

/* openevv's US English text pre-pass, for ReLoq C (openevv does it inside the engine). ev_marks.inc says what
   and why. The stub runs it too, so `make test` sees what ReLoq is handed. */
#include "ev_marks.inc"

/* ReLoq Apple's own addition to the US English pre-pass: a number followed by "Cal" or "cal" is calories. ReLoq C
   reads the word as the name "Cal" ([.1kAl], heard as California's "Cal") whatever stands before it, and food
   labels and menus write calories that way: "0 Cal" read as "0 Cal" (Quinton, 2026-11-26). So:
     "0 Cal" "120 cal" "1,200 Cal." "2.5 cal" "0Cal"  -> "0 calories" ... ("1 Cal" -> "1 calorie"),
     "100-Cal pack"                                    -> "100-calorie pack" (the adjective),
   and "Cal." the way Uber Eats writes it ("$0.00, 0 Cal." on every item and option, "$6.80, 430 - 530 Cal.") loses
   its full stop where the sentence goes on: the engine's own abbreviation rule makes "Cal." followed by a comma or a
   lower-case word "California" ("0 Cal., Add" - Quinton heard it on a pickle's 0 calories, 2026-11-26), and a
   full stop kept there would be a false sentence end ("120 calories. per serving") or, before a comma, the
   pre-pass's "!". So the stop goes before , ; : ) ] } " ' or a lower-case letter, and stays at the end of the text
   or before anything else ("590 Cal. Popular" -> "590 calories. Popular").
   Left alone: a bare "Cal" ("Cal Ripken", "go Cal!"), "CAL", "Calc" / "Cals" / "Cal's" (not the word),
   "B12 cal" (the number is part of a word), ".50 cal" (a calibre: the number starts with its point), and "Cal." with
   no number before it ("Los Angeles, Cal., ...": the engine's California, as it was).
   The number is digits with "," or "." between them, standing on its own: at the start or after anything but a
   letter, a digit or a point. Between it and the word: one space, a no-break space, a hyphen, or nothing. Works
   on the Windows-1252 bytes, whose letters above ASCII count as letters (so "0 Calé" is not the word), while
   their punctuation does not ("0 Cal•" is). Returns a new string, or NULL when there is nothing to change (or no
   memory: the text then goes as it was). */
static int ev_cal_letter(unsigned char c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return 1;
    if (c >= 0xC0) return c != 0xD7 && c != 0xF7;                     /* Latin-1 letters, not the x and divide signs */
    return c == 0x8A || c == 0x8C || c == 0x8E || c == 0x9A || c == 0x9C || c == 0x9E || c == 0x9F
        || c == 0xAA || c == 0xB5 || c == 0xBA;                        /* S/Z/OE with carons, y diaeresis, ordinals, micro */
}
static int ev_cal_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static char *ev_calories(const char *in)
{
    size_t n = strlen(in), i, o = 0, from = 0, hits = 0;
    char *out;
    for (i = 0; i + 3 <= n; i++)
        if ((in[i] == 'C' || in[i] == 'c') && in[i + 1] == 'a' && in[i + 2] == 'l') hits++;
    if (!hits) return NULL;
    out = (char *)malloc(n + hits * 7 + 1);          /* "Cal" -> " calories": at most 6 more bytes each */
    if (!out) return NULL;
    for (i = 0; i + 3 <= n; i++) {
        size_t w = i, d, s;
        int hyphen = 0, glued = 0, one;
        if (!((in[w] == 'C' || in[w] == 'c') && in[w + 1] == 'a' && in[w + 2] == 'l')) continue;
        if (w + 3 < n && (ev_cal_letter((unsigned char)in[w + 3]) || ev_cal_digit((unsigned char)in[w + 3])
                          || in[w + 3] == '\'')) continue;                      /* Calc, Cals, Cal5, Cal's */
        if (w == 0) continue;
        d = w;                                                                  /* d: one past the number's last digit */
        if (in[d - 1] == ' ' || (unsigned char)in[d - 1] == 0xA0) d--;
        else if (in[d - 1] == '-') { d--; hyphen = 1; }
        else glued = 1;
        if (d == 0 || !ev_cal_digit((unsigned char)in[d - 1])) continue;
        s = d;                                                                  /* s: the number's first byte */
        while (s > 0 && (ev_cal_digit((unsigned char)in[s - 1])
                         || ((in[s - 1] == ',' || in[s - 1] == '.') && s > 1 && ev_cal_digit((unsigned char)in[s - 2])
                             && ev_cal_digit((unsigned char)in[s]))))
            s--;
        if (s > 0 && (ev_cal_letter((unsigned char)in[s - 1]) || in[s - 1] == '.')) continue;   /* B12 cal, .50 cal */
        one = d - s == 1 && in[s] == '1';
        memcpy(out + o, in + from, w - from); o += w - from;
        if (glued) out[o++] = ' ';
        memcpy(out + o, hyphen || one ? "calorie" : "calories", hyphen || one ? 7 : 8);
        o += hyphen || one ? 7 : 8;
        from = w + 3;
        if (w + 3 < n && in[w + 3] == '.') {                                    /* "Cal." - the stop is the abbreviation's */
            size_t k = w + 4;
            while (k < n && (in[k] == ' ' || (unsigned char)in[k] == 0xA0)) k++;
            if (k < n && (strchr(",;:)]}\"'", in[k]) || (in[k] >= 'a' && in[k] <= 'z'))) from = w + 4;
        }
        i = from - 1;
    }
    if (from == 0) { free(out); return NULL; }
    memcpy(out + o, in + from, n - from); o += n - from;
    out[o] = 0;
    return out;
}

/* ReLoq Apple's own abbreviation rule for US English (2026-11-29), after calories and before openEVV's pre-pass.
   ReLoq C's built-in abbreviation rules (not the community dictionary, not the pre-pass: each case below reads the
   same with no dictionary loaded and goes away only with the abbreviation dictionary off) read place abbreviations
   wherever they stand, so "WI-FI" was "Wisconsin fi", a bare "TX" "Texas", "Cal. into" "California into", and
   addresses only sometimes ("Sioux City, IA 51101" was "I A fifty-one thousand..."). Quinton, 2026-11-29: "Could it
   just be made smarter?". Here a place abbreviation is a place only in an ADDRESS:
     - a two-letter postal code (the 50 states and PR) after "City," and at the end of the text, a line or a clause
       (. , ; : ) ! ?), or before a ZIP code (5 digits, optionally -4) with or without the comma: written out as the
       state's name, and the ZIP read digit by digit ("Sioux City, IA 51101" -> "Sioux City, Iowa 5 1 1 0 1");
       the six that are also words (HI IN ME OH OK OR) only before a ZIP ("Tulsa, OK" stays "okay");
     - "Cal." after "City," at the end or before a ZIP -> "California".
   Anywhere else the 23 codes the engine itself turns into names are spelled ("TX" -> "T X", "WA" -> "W A"; "CO2" ->
   "C O 2"), every other code is left exactly as it was (the engine reads it as letters or a word already), and
   "Cal." keeps its full stop only where a sentence can end (before a capital, at the end), so neither "California"
   nor a false full stop is left ("turns Cal. into" -> "turns Cal into"). MD, PA, MA and MS, which are also
   credentials or degrees after a name, count as an address only before a ZIP, like the six word-like codes. Kept as
   the engine reads them: NY (New York), NE (northeast), DC (letters), "Calif." (only ever California).
   Also: "WI-FI" -> "WiFi"; "microSD" / "miniSD" -> "micro SD"; "in." with no number before it is the word "in", its
   stop dropped where the sentence goes on and kept as a sentence end (two spaces after it, which ReLoq reads as a
   sentence end rather than "inches") before anything else ("living in. LOL"); "ft." / "feat." with no number before
   and a capitalised word after -> "featuring", "Ft." before a capitalised word -> "Fort" ("Ft. Worth"); "approx." ->
   "approximately". Untouched: Dr., St. (the engine picks saint or street), Mr., Mrs., Jan., vs., and units after a
   number (5 ft., 3 lb., 4 oz., 2 in., 3 sec, sec 3). Returns a new string, or NULL when nothing changed. */
typedef struct { char *p; size_t n, cap; } ev_sbuf;

static int ev_sb_put(ev_sbuf *b, const char *s, size_t k)
{
    if (b->n + k + 1 > b->cap) {
        size_t c = (b->n + k + 1) * 2;
        char *q = (char *)realloc(b->p, c);
        if (!q) return 0;
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, s, k);
    b->n += k;
    b->p[b->n] = 0;
    return 1;
}

static const struct { char code[3]; const char *name; } ev_states[] = {
    {"AL","Alabama"},{"AK","Alaska"},{"AZ","Arizona"},{"AR","Arkansas"},{"CA","California"},{"CO","Colorado"},
    {"CT","Connecticut"},{"DE","Delaware"},{"FL","Florida"},{"GA","Georgia"},{"HI","Hawaii"},{"ID","Idaho"},
    {"IL","Illinois"},{"IN","Indiana"},{"IA","Iowa"},{"KS","Kansas"},{"KY","Kentucky"},{"LA","Louisiana"},
    {"ME","Maine"},{"MD","Maryland"},{"MA","Massachusetts"},{"MI","Michigan"},{"MN","Minnesota"},
    {"MS","Mississippi"},{"MO","Missouri"},{"MT","Montana"},{"NE","Nebraska"},{"NV","Nevada"},
    {"NH","New Hampshire"},{"NJ","New Jersey"},{"NM","New Mexico"},{"NY","New York"},{"NC","North Carolina"},
    {"ND","North Dakota"},{"OH","Ohio"},{"OK","Oklahoma"},{"OR","Oregon"},{"PA","Pennsylvania"},
    {"RI","Rhode Island"},{"SC","South Carolina"},{"SD","South Dakota"},{"TN","Tennessee"},{"TX","Texas"},
    {"UT","Utah"},{"VT","Vermont"},{"VA","Virginia"},{"WA","Washington"},{"WV","West Virginia"},
    {"WI","Wisconsin"},{"WY","Wyoming"},{"PR","Puerto Rico"},
};

static const char *ev_state_name(const char *s)
{
    size_t i;
    for (i = 0; i < sizeof ev_states / sizeof ev_states[0]; i++)
        if (s[0] == ev_states[i].code[0] && s[1] == ev_states[i].code[1]) return ev_states[i].name;
    return NULL;
}

/* The postal codes an address needs a ZIP for: the six that are also English words, and four that are also
   credentials or degrees after a name ("Jane Smith, MD", "Tom Lee, PA", "BA, MA", "MS"). */
static int ev_state_is_word(const char *s)
{
    static const char *w[] = { "HI", "IN", "ME", "OH", "OK", "OR", "MD", "PA", "MA", "MS" };
    size_t i;
    for (i = 0; i < sizeof w / sizeof w[0]; i++) if (s[0] == w[i][0] && s[1] == w[i][1]) return 1;
    return 0;
}

/* The postal codes ReLoq C reads as the state's name wherever they stand (measured on 2.0, alone, mid-sentence and
   before a noun: "TX card" is "Texas card"). Outside an address these are spelled; every other code it already reads
   as letters or as a word, so those are left exactly as they were (spelling "ID" as "I D" would change its sound).
   NY is not here on purpose: "NY Times" is the New York Times. */
static int ev_state_spelled(const char *s)
{
    static const char *w[] = { "AR", "AZ", "FL", "GA", "IL", "KS", "KY", "MN", "MT", "NC", "ND", "NH", "NJ", "NM",
                               "RI", "SC", "TN", "TX", "UT", "WA", "WI", "WV", "WY" };
    size_t i;
    for (i = 0; i < sizeof w / sizeof w[0]; i++) if (s[0] == w[i][0] && s[1] == w[i][1]) return 1;
    return 0;
}

static int ev_pl_space(unsigned char c) { return c == ' ' || c == 0xA0 || c == '\t'; }
static int ev_pl_alnum(unsigned char c) { return ev_cal_letter(c) || ev_cal_digit(c); }
static int ev_pl_upper(unsigned char c) { return c >= 'A' && c <= 'Z'; }
static int ev_pl_lower(unsigned char c) { return c >= 'a' && c <= 'z'; }

/* "City," just before t[s] (spaces skipped): a comma after a word that begins with a capital. */
static int ev_pl_city_before(const char *t, size_t s)
{
    size_t k = s;
    while (k > 0 && ev_pl_space((unsigned char)t[k - 1])) k--;
    if (k == 0 || t[k - 1] != ',') return 0;
    k--;
    while (k > 0 && ev_pl_space((unsigned char)t[k - 1])) k--;
    if (k == 0 || !ev_cal_letter((unsigned char)t[k - 1])) return 0;
    while (k > 0 && (ev_cal_letter((unsigned char)t[k - 1]) || t[k - 1] == '.' || t[k - 1] == '\'' || t[k - 1] == '-')) k--;
    return ev_pl_upper((unsigned char)t[k]);
}

/* A ZIP code after t[e] (at least one space first): its digits [*zs, *ze), ZIP+4 included. */
static int ev_pl_zip_after(const char *t, size_t n, size_t e, size_t *zs, size_t *ze)
{
    size_t k = e, d;
    if (k >= n || !ev_pl_space((unsigned char)t[k])) return 0;
    while (k < n && ev_pl_space((unsigned char)t[k])) k++;
    for (d = 0; d < 5; d++) if (k + d >= n || !ev_cal_digit((unsigned char)t[k + d])) return 0;
    if (k + 5 < n && ev_pl_alnum((unsigned char)t[k + 5])) return 0;
    *zs = k;
    *ze = k + 5;
    if (k + 10 <= n && t[k + 5] == '-') {
        for (d = 6; d < 10; d++) if (!ev_cal_digit((unsigned char)t[k + d])) return 1;
        if (k + 10 == n || !ev_pl_alnum((unsigned char)t[k + 10])) *ze = k + 10;
    }
    return 1;
}

/* Where an address line can end after t[e]: the end of the text or a line, or a clause mark. */
static int ev_pl_end_after(const char *t, size_t n, size_t e)
{
    size_t k = e;
    while (k < n && ev_pl_space((unsigned char)t[k])) k++;
    return k == n || strchr("\r\n.,;:)!?", t[k]) != NULL;
}

/* The first character after t[k] that is not a space (0 at the end). */
static unsigned char ev_pl_next(const char *t, size_t n, size_t k)
{
    while (k < n && ev_pl_space((unsigned char)t[k])) k++;
    return k < n ? (unsigned char)t[k] : 0;
}

/* The sentence goes on after an abbreviation's stop: a lower-case word or a mark that cannot start a sentence. */
static int ev_pl_continues(unsigned char c) { return c && (ev_pl_lower(c) || strchr(",;:)]}\"'", (char)c)); }

/* A number ends just before t[s] (spaces skipped): "5 in.", "3-4 in." */
static int ev_pl_number_before(const char *t, size_t s)
{
    size_t k = s;
    while (k > 0 && ev_pl_space((unsigned char)t[k - 1])) k--;
    return k > 0 && ev_cal_digit((unsigned char)t[k - 1]);
}

static int ev_pl_word_is(const char *t, size_t s, size_t e, const char *w)
{
    size_t k = strlen(w);
    return e - s == k && memcmp(t + s, w, k) == 0;
}

static int ev_pl_zip(ev_sbuf *o, const char *t, size_t zs, size_t ze)       /* "51101" -> "5 1 1 0 1" */
{
    size_t k;
    int ok = 1, first = 1;
    for (k = zs; k < ze && ok; k++) {
        if (t[k] == '-') { ok = ev_sb_put(o, ",", 1); continue; }   /* ZIP+4: a short pause before the four */
        if (!first) ok = ev_sb_put(o, " ", 1);
        if (ok) ok = ev_sb_put(o, t + k, 1);
        first = 0;
    }
    return ok;
}

static char *ev_places(const char *t)
{
    size_t n = strlen(t), i = 0, zs, ze;
    ev_sbuf o = { NULL, 0, 0 };
    int changed = 0, ok = 1;
    if (!ev_sb_put(&o, "", 0)) return NULL;
    while (i < n && ok) {
        size_t s = i, e = i;
        if (!ev_pl_alnum((unsigned char)t[i]) || (i > 0 && ev_pl_alnum((unsigned char)t[i - 1]))) {
            ok = ev_sb_put(&o, t + i, 1); i++; continue;
        }
        while (e < n && ev_pl_alnum((unsigned char)t[e])) e++;           /* the word t[s, e) */
        /* WI-FI (capital WI): the engine's Wisconsin; any other spelling of Wi-Fi it already reads as Wi-Fi */
        if (e - s == 2 && t[s] == 'W' && t[s + 1] == 'I' && e + 3 <= n && t[e] == '-'
            && (t[e + 1] == 'F' || t[e + 1] == 'f') && (t[e + 2] == 'I' || t[e + 2] == 'i')
            && (e + 3 == n || !ev_pl_alnum((unsigned char)t[e + 3]))) {
            ok = ev_sb_put(&o, "WiFi", 4); i = e + 3; changed = 1; continue;
        }
        /* microSD, miniSD, microSDXC: the prefix as its own word, so SD is spelled */
        if ((e - s >= 7 && strncasecmp(t + s, "micro", 5) == 0 && t[s + 5] == 'S' && t[s + 6] == 'D')
            || (e - s >= 6 && strncasecmp(t + s, "mini", 4) == 0 && t[s + 4] == 'S' && t[s + 5] == 'D')) {
            size_t p = t[s + 2] == 'c' || t[s + 2] == 'C' ? 5 : 4;      /* micro / mini */
            ok = ev_sb_put(&o, t + s, p) && ev_sb_put(&o, " ", 1) && ev_sb_put(&o, t + s + p, e - s - p);
            i = e; changed = 1; continue;
        }
        /* a postal code glued to digits (CO2, the engine's "co two"): spelled */
        if (e - s >= 3 && ev_pl_upper((unsigned char)t[s]) && ev_pl_upper((unsigned char)t[s + 1])
            && (ev_state_spelled(t + s) || (t[s] == 'C' && t[s + 1] == 'O'))) {
            size_t k = s + 2;
            while (k < e && ev_cal_digit((unsigned char)t[k])) k++;
            if (k == e) {
                char sp[4] = { t[s], ' ', t[s + 1], ' ' };
                ok = ev_sb_put(&o, sp, 4) && ev_sb_put(&o, t + s + 2, e - s - 2);
                i = e; changed = 1; continue;
            }
        }
        /* a two-letter postal code - not inside an identifier, a domain or a path (WA_OWNER, Member_ID, ID.me, a/CA) */
        if (e - s == 2 && ev_pl_upper((unsigned char)t[s]) && ev_pl_upper((unsigned char)t[s + 1]) && ev_state_name(t + s)
            && !(s > 0 && strchr("-_@/.\\", t[s - 1]))
            && !(e < n && strchr("-_@/", t[e]) && e + 1 < n && ev_pl_alnum((unsigned char)t[e + 1]))
            && !(e < n && t[e] == '.' && e + 1 < n && ev_pl_alnum((unsigned char)t[e + 1]))) {
            const char *name = ev_state_name(t + s);
            int word = ev_state_is_word(t + s);
            int zip = ev_pl_zip_after(t, n, e, &zs, &ze);
            int addr = zip || (!word && ev_pl_city_before(t, s) && ev_pl_end_after(t, n, e));
            if (addr) {
                ok = ev_sb_put(&o, name, strlen(name));
                if (ok && zip) { ok = ev_sb_put(&o, " ", 1) && ev_pl_zip(&o, t, zs, ze); i = ze; }
                else i = e;
                changed = 1; continue;
            }
            if (ev_state_spelled(t + s)) {
                char sp[3] = { t[s], ' ', t[s + 1] };
                ok = ev_sb_put(&o, sp, 3); i = e; changed = 1; continue;
            }
            ok = ev_sb_put(&o, t + s, e - s); i = e; continue;
        }
        /* Cal. with no number before it (a number before it is calories, above) */
        if (ev_pl_word_is(t, s, e, "Cal") && e < n && t[e] == '.') {
            int zip = ev_pl_zip_after(t, n, e + 1, &zs, &ze);
            if (ev_pl_city_before(t, s) && (zip || ev_pl_end_after(t, n, e + 1))) {
                ok = ev_sb_put(&o, "California", 10);
                if (ok && zip) { ok = ev_sb_put(&o, " ", 1) && ev_pl_zip(&o, t, zs, ze); i = ze; }
                else if (ev_pl_continues(ev_pl_next(t, n, e + 1))) i = e + 1;   /* "Cal., is" - the stop is the abbreviation's */
                else i = e;                                         /* "Los Angeles, Cal." keeps its sentence end */
                changed = 1; continue;
            }
            if (ev_pl_continues(ev_pl_next(t, n, e + 1))) {
                ok = ev_sb_put(&o, "Cal", 3); i = e + 1; changed = 1; continue;
            }
            ok = ev_sb_put(&o, t + s, e - s); i = e; continue;
        }
        /* in. that is not inches */
        if (ev_pl_word_is(t, s, e, "in") && e < n && t[e] == '.' && !ev_pl_number_before(t, s)) {
            unsigned char nx = ev_pl_next(t, n, e + 1);
            if (ev_pl_continues(nx)) { ok = ev_sb_put(&o, "in", 2); i = e + 1; changed = 1; continue; }
            if (nx) { ok = ev_sb_put(&o, "in. ", 4); i = e + 1; changed = 1; continue; }   /* a sentence end, not inches */
            ok = ev_sb_put(&o, t + s, e - s); i = e; continue;
        }
        /* ft. / feat. before a name: featuring; Ft. before a name: Fort */
        if ((ev_pl_word_is(t, s, e, "ft") || ev_pl_word_is(t, s, e, "feat") || ev_pl_word_is(t, s, e, "Ft"))
            && !ev_pl_number_before(t, s)) {
            size_t k = e < n && t[e] == '.' ? e + 1 : e;
            if (k < n && ev_pl_space((unsigned char)t[k]) && ev_pl_upper(ev_pl_next(t, n, k))
                && (t[s] == 'f' || k > e)) {
                const char *w = t[s] == 'F' ? "Fort" : "featuring";
                ok = ev_sb_put(&o, w, strlen(w)); i = k; changed = 1; continue;
            }
        }
        /* approx. */
        if (ev_pl_word_is(t, s, e, "approx") && e < n && t[e] == '.') {
            unsigned char nx = ev_pl_next(t, n, e + 1);
            int on = ev_pl_continues(nx) || ev_cal_digit(nx) || nx == '$';
            ok = ev_sb_put(&o, on ? "approximately" : "approximately.", on ? 13 : 14);
            i = e + 1; changed = 1; continue;
        }
        ok = ev_sb_put(&o, t + s, e - s);
        i = e;
    }
    if (!ok || !changed) { free(o.p); return NULL; }
    return o.p;
}

static char *ev_prepare_text(const char *utf8, int32_t lang)
{
    char *b = ev_lang_takes_utf8(lang) ? ev_text_utf8_clean(utf8) : ev_text_to_bytes(utf8), *p;
    if (b && !ev_voice_tags_on)
        for (p = b; *p; p++) if (*p == '`') *p = ' ';
    /* US English only, as openevv: the mode is 0 (default reading) unless the text itself sets one with `ts,
       which mk_rewrite follows token by token. Ours first (calories, then the place and abbreviation rule, above),
       so the pre-pass sees plain words. */
    if (b && lang == EV_LANG_ENUS && !ev_prepass_off) {
        char *r = ev_calories(b);
        if (r) { free(b); b = r; }
        r = ev_places(b);
        if (r) { free(b); b = r; }
        r = mk_prepass(b, 0);
        if (r) { free(b); b = r; }
    }
    return b;
}

/* "Phrase prediction" (ev_bridge.h): process-wide, default OFF (ReLoq C's and its NVDA add-on's); the app's switch reaches it through
   configureEngine() before every request. */
static volatile int ev_phrase_prediction_on = 0;

void ev_set_phrase_prediction(int on) { ev_phrase_prediction_on = on ? 1 : 0; }
int ev_phrase_prediction(void) { return ev_phrase_prediction_on; }

/* The tone controls (ev_bridge.h), packed into ONE word so a request on another thread never reads half of a
   change: bits 0-4 bass + 12, 5-9 midrange + 12, 10-14 treble + 12, bit 15 Mellow. 12|12<<5|12<<10 = all flat. */
#define EV_TONE_FLAT (12 | 12 << 5 | 12 << 10)
static volatile int ev_tone_word = EV_TONE_FLAT;
static int ev_tone_clamp(int db) { return db < -12 ? -12 : db > 12 ? 12 : db; }
void ev_set_tone(int bass_db, int mid_db, int treble_db, int mellow)
{
    ev_tone_word = (ev_tone_clamp(bass_db) + 12) | (ev_tone_clamp(mid_db) + 12) << 5
                 | (ev_tone_clamp(treble_db) + 12) << 10 | (mellow ? 1 : 0) << 15;
}
void ev_tone(int *bass_db, int *mid_db, int *treble_db, int *mellow)
{
    int w = ev_tone_word;
    if (bass_db) *bass_db = (w & 31) - 12;
    if (mid_db) *mid_db = (w >> 5 & 31) - 12;
    if (treble_db) *treble_db = (w >> 10 & 31) - 12;
    if (mellow) *mellow = w >> 15 & 1;
}

/* "Shorten pauses" (ev_bridge.h): RELOQ_ECI_PAUSE_MODE, 0 (ReLoq's default) ... 2. One int, so a request on
   another thread reads either the old value or the new one. */
static volatile int ev_pause_mode_on = 0;
void ev_set_pause_mode(int mode) { ev_pause_mode_on = mode < 0 ? 0 : mode > 2 ? 2 : mode; }
int ev_pause_mode(void) { return ev_pause_mode_on; }

/* "Abbreviation dictionary" (ev_bridge.h): on by default, the engine's own default; eciDictionary 0 on, 1 off. */
static volatile int ev_abbreviations_on = 1;
void ev_set_abbreviations(int on) { ev_abbreviations_on = on ? 1 : 0; }
int ev_abbreviations(void) { return ev_abbreviations_on; }

int ev_text_fold(const char *utf8, char *out, int room) { return ev_text_fold_lang(utf8, EV_LANG_ENUS, out, room); }

int ev_text_fold_lang(const char *utf8, int32_t lang, char *out, int room)
{
    char *b;
    if (!out || room <= 0) return -1;
    out[0] = 0;
    if (!utf8) return 0;
    b = ev_prepare_text(utf8, lang);
    if (!b) return -1;
    strncpy(out, b, (size_t)room - 1);
    out[room - 1] = 0;
    free(b);
    return (int)strlen(out);
}

#if ELOQUENCE_ENGINE

/* ======================================================================
 * THE ENGINE SEAM - the real engine through include/eci.h
 * ======================================================================
 *
 * What this expects (Engine/README.md; `make engine` puts them there):
 *   - Engine/reloq-include/eci.h, reloq_eci.h, reloq_build.h   ReLoq C's published headers and
 *                                     the build line;
 *   - Engine/reloq.xcframework        ReLoq C as one static archive per slice (iPhone, iPhone
 *                                     simulator, Mac), linked into EloquenceEngine.framework;
 *   - ECI_STATIC defined for this file too, so eci.h declares plain functions.
 *
 * How the engine is driven (docs/using.md "Route one", docs/quirks.md):
 *   eciNewEx -> eciRegisterCallback -> eciSetOutputBuffer (FIRST, or eciAddText refuses: the
 *   engine has no audio device here) -> per utterance: eciSetParam(eciSampleRate) when the rate
 *   changed, eciCopyVoice(preset -> 0), eciSetVoiceParam x 8 on voice 0, eciAddText,
 *   eciSynthesize, then poll eciSpeaking (that pumps the message queue) and eciSynchronize.
 *   The callback runs on the engine's own thread; it copies samples out and returns
 *   eciDataProcessed, or eciDataAbort to stop (the engine then finishes the message it is on and
 *   goes quiet - nothing can abandon an utterance). It must never call back into the instance.
 *
 * The sample rate is a runtime setting of an instance: ReLoq C takes the seven ECI rate codes and
 * synthesises at each (ev_bridge.h, ev_sample_rate_supported).
 */

#ifndef ECI_STATIC
#define ECI_STATIC 1
#endif
/* Which engine source the archive was built from, written when the xcframework is copied in
   (Engine/README.md), so the extension's status line says which engine is really loaded:
   Engine/reloq-include/reloq_build.h. */
#if defined(__has_include)
#if EV_RELOQ && __has_include("reloq_build.h")
#include "reloq_build.h"
#endif
#endif
#ifndef EV_ENGINE_BUILD
#define EV_ENGINE_BUILD "unknown"
#endif
#include "eci.h"
#include <time.h>
#ifndef ECI_VERSION_LENGTH
#define ECI_VERSION_LENGTH 20        /* ReLoq's eci.h has no name for it; the ECI convention is 20 */
#endif

#define EV_FRAME 2048

struct ev_voice {
    ECIHand   h;
    int       preset;
    short     frame[EV_FRAME];
    ev_pcm_fn cb;
    void     *user;
    int       stopped;
    int32_t   rate_hz;      /* what the instance is set to; 0 = not yet set by us */
    ECIDictHand dict;       /* the community dictionary set in force, or NULL */
    int       dict_gen;     /* the ev_dict_gen it was built for */
    int       main_rc, abbr_rc, root_added;
    int       user_added;   /* the user's own main + abbreviation entries the engine took */
    int       input_type;   /* eciInputType as last set: 0 plain text (the engine's default), 1 annotations */
    int32_t   lang;         /* the engine's language/dialect number (EV_LANG_*) */
    int       phrase_pred;  /* the phrase prediction (env 11) the instance has */
    int       tone;         /* ReLoq: the tone word (ev_tone_word) the instance has; EV_TONE_FLAT = ReLoq's defaults */
    int       pause_mode;   /* ReLoq: RELOQ_ECI_PAUSE_MODE as the instance has it; 0 = ReLoq's default */
    int       abbr_off;     /* eciDictionary as the instance has it: 0 = abbreviations expanded (the default), 1 = not */
    int       engine_error; /* ReLoq: RELOQ_ECI_LAST_ERROR after a failed eciSynthesize (0 = none) */
    int       engine_stage; /* ReLoq: RELOQ_ECI_FAILURE_STAGE with it */
};

/* Environment parameter 11, phrase prediction. eci.h gives it no name (IBM's did not publish one). */
#define EV_ECI_PHRASE_PREDICTION 11

static int ECICALL ev_on_message(ECIHand h, ECIMessage msg, int param, void *data);

/* A new engine instance for `v`, made with phrase prediction `pp`, its callback and output buffer in
   place. Returns 0 ok, -1 failed (v->h is then NULL_ECI_HAND). */
static int ev_voice_new_instance(ev_voice *v, int pp)
{
    /* ReLoq C: phrase prediction is the instance's own parameter (and eciSetDefaultParam(11) is refused). */
    v->h = eciNewEx((int)v->lang);
    if (v->h == NULL_ECI_HAND && v->lang == EV_LANG_ENUS) v->h = eciNew();
    if (v->h == NULL_ECI_HAND) return -1;
    if (eciSetParam(v->h, EV_ECI_PHRASE_PREDICTION, pp) < 0) pp = eciGetParam(v->h, EV_ECI_PHRASE_PREDICTION);
    v->phrase_pred = pp;
    v->tone = EV_TONE_FLAT;   /* a new instance has ReLoq's defaults: flat, Mellow off */
    v->pause_mode = 0;        /* and its original pauses */
    v->abbr_off = 0;          /* and its abbreviations expanded */
    v->rate_hz = 0;
    v->input_type = 0;
    eciRegisterCallback(v->h, ev_on_message, v);
    if (!eciSetOutputBuffer(v->h, EV_FRAME, v->frame)) {
        eciDelete(v->h);
        v->h = NULL_ECI_HAND;
        return -1;
    }
    return 0;
}

static int ECICALL ev_on_message(ECIHand h, ECIMessage msg, int param, void *data)
{
    ev_voice *v = (ev_voice *)data;
    (void)h;
    if (msg == eciWaveformBuffer) {
        if (v->stopped) return eciDataAbort;
        /* `param` is a count of SAMPLES; the buffer is reused for every message, so the consumer
           must have copied it before this returns (PCMStream.append does). */
        if (v->cb && v->cb(v->frame, param, v->user) != 0) {
            v->stopped = 1;
            return eciDataAbort;
        }
    }
    return eciDataProcessed;
}

int ev_engine_present(void) { return 1; }

const char *ev_engine_name(void) { return "reloq"; }
#ifndef EV_RELOQ_VERSION
#define EV_RELOQ_VERSION "?"
#endif

const char *ev_engine_description(void)
{
    static char desc[ECI_VERSION_LENGTH + 128];
    if (!desc[0]) {
        char ver[ECI_VERSION_LENGTH + 1];
        memset(ver, 0, sizeof ver);
        eciVersion(ver);
        /* ReLoq's eciVersion answers its ECI interface level ("1.2.2"), not the release: the release comes
           from the build header (the version its tree says it is). */
        snprintf(desc, sizeof desc, "ReLoq C %s ECI %s build %s", EV_RELOQ_VERSION, ver[0] ? ver : "?", EV_ENGINE_BUILD);
    }
    return desc;
}

void ev_voice_engine_error(ev_voice *v, int *code, int *stage)
{
    if (code) *code = v ? v->engine_error : 0;
    if (stage) *stage = v ? v->engine_stage : 0;
}

static int ECICALL ev_discard(ECIHand h, ECIMessage msg, int param, void *data)
{
    (void)h; (void)msg; (void)param; (void)data;
    return eciDataProcessed;
}

void ev_voice_prime(ev_voice *v)
{
    /* one letter, completed, into nothing: ReLoq then prepares the instance for the next request (ev_bridge.h) */
    if (!v || v->h == NULL_ECI_HAND) return;
    eciRegisterCallback(v->h, ev_discard, NULL);
    eciClearInput(v->h);
    if (eciAddText(v->h, "a")) eciSynthesize(v->h);
    eciSynchronize(v->h);
    eciClearInput(v->h);
    eciRegisterCallback(v->h, ev_on_message, v);
}

ev_voice *ev_voice_open(int preset) { return ev_voice_open_lang(preset, EV_LANG_ENUS); }

ev_voice *ev_voice_open_lang(int preset, int32_t lang)
{
    ev_voice *v;
    if (preset < 1 || preset > EV_PRESETS || ev_lang_index(lang) < 0) return NULL;
    v = (ev_voice *)calloc(1, sizeof *v);
    if (!v) return NULL;
    v->preset = preset;
    v->lang = lang;
    v->main_rc = v->abbr_rc = -1;
    if (ev_voice_new_instance(v, ev_phrase_prediction_on) != 0) { free(v); return NULL; }
    return v;
}

void ev_voice_close(ev_voice *v)
{
    if (!v) return;
    if (v->h != NULL_ECI_HAND) eciDelete(v->h);
    free(v);
}

/* ---- the community dictionary on one handle ---- */

static void ev_voice_drop_dict(ev_voice *v)
{
    if (v->dict) {
        eciSetDict(v->h, NULL_DICT_HAND);
        eciDeleteDict(v->h, v->dict);
        v->dict = NULL;
    }
    v->main_rc = v->abbr_rc = -1;
    v->root_added = 0;
    v->user_added = 0;
}

typedef struct { ev_voice *v; } ev_root_ctx;

static int ev_root_add(const char *key, void *user)
{
    ev_voice *v = ((ev_root_ctx *)user)->v;
    const char *val = ev_root_value(key);
    const char *have;
    if (!val) return 0;
    have = eciDictLookup(v->h, v->dict, eciRootDict, key);
    if (have && *have) return 1;
    if (eciUpdateDict(v->h, v->dict, eciRootDict, key, val) == eciDictNoError) v->root_added++;
    return 1;
}

/* The engine matches main-file keys exactly, so "iOS" misses the file's "ios"/"IOS"/"Ios". For a word
   the file lists in several capitalisations, add the spelling actually written, with the same reading. */
static int ev_main_ci_add(const char *word, void *user)
{
    ev_voice *v = ((ev_root_ctx *)user)->v;
    char low[128];
    const char *val, *have;
    size_t i, n = strlen(word);
    if (n >= sizeof low) return 0;
    for (i = 0; i <= n; i++) low[i] = (char)ev_lower((unsigned char)word[i]);
    /* the user's own entry in any capitalisation first ("hello" also covers "Hello" at the start of a
       sentence), then the community file's words listed in several capitalisations */
    if (ev_skipped(low)) return 0;
    val = ev_dict_table_find(ev_user_main_ci, low);
    if (!val && v->main_rc == 0 && !ev_cur->community_off) val = ev_dict_table_find(ev_main_ci_table, low);
    if (!val) return 0;
    have = eciDictLookup(v->h, v->dict, eciMainDict, word);
    if (have && *have) return 0;
    if (eciUpdateDict(v->h, v->dict, eciMainDict, word, val) == eciDictNoError) v->root_added++;
    return 0;
}

/* Whether any dictionary at all is configured: the community files or the user's own. Lock held. */
static int ev_dict_any(void)
{
    return ev_dict_path[0][0] || ev_dict_path[1][0] || ev_dict_path[2][0]
        || ev_user_main || ev_user_root || ev_user_abbr;
}

/* Brings this handle's dictionary up to the process-wide configuration, then hands the engine the
   root entries for the words about to be spoken (ev_bridge.h says why not the whole file). */
/* ev_skipped for a key as written (the user's exact-case tables). Lock held. */
static int ev_skipped_exact(const char *key)
{
    char low[128];
    size_t i, n = strlen(key);
    if (n >= sizeof low) return 0;
    for (i = 0; i <= n; i++) low[i] = (char)ev_lower((unsigned char)key[i]);
    return ev_skipped(low);
}

static void ev_voice_prepare_dict(ev_voice *v, const char *bytes)
{
    ev_dict_slot *slot = ev_slot(v->lang);
    if (!slot) return;
    pthread_mutex_lock(&ev_dict_lock);
    ev_cur = slot;
    if (v->dict_gen != ev_dict_gen || v->root_added >= EV_DICT_ROOT_RESET) {
        ev_voice_drop_dict(v);
        if (ev_dict_any()) {
            v->dict = eciNewDict(v->h);
            if (v->dict) {
                int i;
                /* UK English loads the adapted copies; a language that adapts but has none (it could not be
                   written) loads nothing rather than the US entries as they are */
                if (ev_dict_path[0][0] && !ev_cur->community_off)
                    v->main_rc = !ev_lang_adapts_us_entries(v->lang) ? eciLoadDict(v->h, v->dict, eciMainDict, ev_dict_path[0])
                               : ev_cur->adapted[0][0] ? eciLoadDict(v->h, v->dict, eciMainDict, ev_cur->adapted[0]) : -1;
                if (ev_dict_path[2][0] && !ev_cur->community_off)
                    v->abbr_rc = !ev_lang_adapts_us_entries(v->lang) ? eciLoadDict(v->h, v->dict, eciAbbvDict, ev_dict_path[2])
                               : ev_cur->adapted[2][0] ? eciLoadDict(v->h, v->dict, eciAbbvDict, ev_cur->adapted[2]) : -1;
                /* the user's own whole words and abbreviations on top: an entry with a community
                   entry's key replaces it (eciUpdateDict over a loaded key, measured 2026-09-24) */
                v->user_added = 0;
                for (i = 0; ev_user_main && i < ev_user_main->n; i++)
                    if (!ev_skipped_exact(ev_user_main->pairs[i].key)
                        && eciUpdateDict(v->h, v->dict, eciMainDict, ev_user_main->pairs[i].key,
                                         ev_user_main->pairs[i].val) == eciDictNoError) v->user_added++;
                for (i = 0; ev_user_abbr && i < ev_user_abbr->n; i++)
                    if (!ev_skipped_exact(ev_user_abbr->pairs[i].key)
                        && eciUpdateDict(v->h, v->dict, eciAbbvDict, ev_user_abbr->pairs[i].key,
                                         ev_user_abbr->pairs[i].val) == eciDictNoError) v->user_added++;
                if (eciSetDict(v->h, v->dict) != 0) ev_voice_drop_dict(v);
            }
        }
        v->dict_gen = ev_dict_gen;
    }
    if (v->dict && (ev_root_table || ev_user_root)) {
        ev_root_ctx ctx;
        ctx.v = v;
        ev_each_word(bytes, ev_root_add, &ctx);
    }
    if (v->dict && ((ev_main_ci_table && v->main_rc == 0) || ev_user_main_ci)) {
        ev_root_ctx ctx;
        ctx.v = v;
        ev_each_word_as_written(bytes, ev_main_ci_add, &ctx);
    }
    pthread_mutex_unlock(&ev_dict_lock);
}

void ev_voice_dict_report(ev_voice *v, ev_dict_report *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->main_rc = out->abbr_rc = -1;
    if (!v) return;
    out->in_force = v->dict != NULL;
    out->main_rc = v->main_rc;
    out->abbr_rc = v->abbr_rc;
    out->root_added = v->root_added;
    out->user_added = v->user_added;
}

int ev_voice_preset_params(ev_voice *v, ev_voice_params *out)
{
    if (!v || !out) return -1;
    out->gender            = eciGetVoiceParam(v->h, v->preset, eciGender);
    out->head_size         = eciGetVoiceParam(v->h, v->preset, eciHeadSize);
    out->pitch_baseline    = eciGetVoiceParam(v->h, v->preset, eciPitchBaseline);
    out->pitch_fluctuation = eciGetVoiceParam(v->h, v->preset, eciPitchFluctuation);
    out->roughness         = eciGetVoiceParam(v->h, v->preset, eciRoughness);
    out->breathiness       = eciGetVoiceParam(v->h, v->preset, eciBreathiness);
    out->speed             = eciGetVoiceParam(v->h, v->preset, eciSpeed);
    out->volume            = eciGetVoiceParam(v->h, v->preset, eciVolume);
    return 0;
}

void ev_voice_engine_name(ev_voice *v, char *out, int room)
{
    char name[ECI_VOICE_NAME_LENGTH + 1];
    if (!out || room <= 0) return;
    out[0] = 0;
    if (!v) return;
    memset(name, 0, sizeof name);
    if (eciGetVoiceName(v->h, v->preset, name)) {
        strncpy(out, name, (size_t)room - 1);
        out[room - 1] = 0;
    }
}

int ev_voice_speak(ev_voice *v, const char *text, const ev_request *req, ev_pcm_fn cb, void *user)
{
    ev_voice_params eff;
    char *bytes;
    struct timespec nap = { 0, 2 * 1000 * 1000 };
    int i;

    if (!v || !req || !cb) return -1;
    if (ev_speakable_chars(text) == 0) return 0;
    if (!ev_sample_rate_supported(req->sample_rate)) return -1;

    /* ReLoq C: phrase prediction is the instance's own parameter; set it when it changed. */
    if (v->phrase_pred != ev_phrase_prediction_on) {
        if (eciSetParam(v->h, EV_ECI_PHRASE_PREDICTION, ev_phrase_prediction_on) < 0) return -1;
        v->phrase_pred = ev_phrase_prediction_on;
    }
    /* The tone controls: each told to the instance only when it differs from what the instance has, so at the
       defaults (EV_TONE_FLAT, ReLoq's own) nothing is ever set. ReLoq builds the equaliser afresh for every
       synthesis from these, and Mellow is read at every eciSynthesize: the next utterance hears a change. */
    {
        int want = ev_tone_word;
        if (want != v->tone) {
            if ((want & 31) != (v->tone & 31) && eciSetParam(v->h, RELOQ_ECI_EQ_LOW, want & 31) < 0) return -1;
            if ((want >> 5 & 31) != (v->tone >> 5 & 31) && eciSetParam(v->h, RELOQ_ECI_EQ_MID, want >> 5 & 31) < 0) return -1;
            if ((want >> 10 & 31) != (v->tone >> 10 & 31) && eciSetParam(v->h, RELOQ_ECI_EQ_HIGH, want >> 10 & 31) < 0) return -1;
            if ((want >> 15 & 1) != (v->tone >> 15 & 1) && eciSetParam(v->h, RELOQ_ECI_MELLOW_MODE, want >> 15 & 1) < 0) return -1;
            v->tone = want;
        }
    }
    /* "Shorten pauses", the same way: told to the instance only when it differs, so at the default (0, the
       original pauses) nothing is set. The engine reads it at every synthesis: the next utterance hears it. */
    {
        int want = ev_pause_mode_on;
        if (want != v->pause_mode) {
            if (eciSetParam(v->h, RELOQ_ECI_PAUSE_MODE, want) < 0) return -1;
            v->pause_mode = want;
        }
    }
    /* "Abbreviation dictionary", the same way: eciDictionary 0 (the engine's default, so nothing is set) or 1. */
    {
        int want = ev_abbreviations_on ? 0 : 1;
        if (want != v->abbr_off) {
            if (eciSetParam(v->h, eciDictionary, want) < 0) return -1;
            v->abbr_off = want;
        }
    }

    ev_apply_prosody(&req->voice, &req->prosody, &eff);

    /* The rate. Set only when it changes: setting it rebuilds the output path (ReLoq: both its
       sessions). eciSetParam answers -1 when it refused.
       ReLoq C takes the ECI rate CODE (0-6), and synthesises at that rate.
       openevv takes hertz (eci.h: "any number of 8,000 or more as a rate in hertz"). */
    if (v->rate_hz != req->sample_rate) {
        if (eciSetParam(v->h, eciSampleRate, ev_rate_code(req->sample_rate)) < 0) return -1;
        v->rate_hz = req->sample_rate;
    }

    /* Voice 0 is the one spoken in; start from the preset, then the eight. */
    if (!eciCopyVoice(v->h, v->preset, 0)) return -1;
    {
        const int32_t vals[8] = { eff.gender, eff.head_size, eff.pitch_baseline, eff.pitch_fluctuation,
                                  eff.roughness, eff.breathiness, eff.speed, eff.volume };
        for (i = 0; i < 8; i++) {
            if (eciSetVoiceParam(v->h, 0, i, vals[i]) < 0) return -1;
        }
    }

    bytes = ev_prepare_text(text, v->lang);
    if (!bytes) return -1;

    /* Annotations: eciInputType 1 only while voice tags are on (NVDA sets 1 and strips the backticks
       instead; with every backtick already gone the two read the same, and 0 keeps the engine's input
       exactly what it was before the option existed). While tags are on, a `ts left in force by an
       earlier utterance on this pooled handle is put back to ordinary reading first. */
    {
        int want = ev_voice_tags_on ? 1 : 0;
        if (v->input_type != want) {
            if (eciSetParam(v->h, eciInputType, want) < 0) { free(bytes); return -1; }
            v->input_type = want;
        }
        if (want && eciGetParam(v->h, eciTextMode) != 0) eciSetParam(v->h, eciTextMode, 0);
    }

    ev_voice_prepare_dict(v, bytes);

    v->cb = cb;
    v->user = user;
    v->stopped = 0;
    v->engine_error = 0;
    v->engine_stage = 0;

    /* ReLoq C runs the whole utterance INSIDE eciSynthesize, on this thread, and reports a callback's
       eciDataAbort as a failure (RELOQ_ECI_CALLBACK; a concurrent stop as RELOQ_ECI_CANCELLED), where
       openevv answers success and the bridge reads v->stopped - so a stop we asked for is a stop, not an
       error. Its own hosts clear the input queue around every job (android/native/reloq_jni.c): a
       refused job leaves its text queued otherwise. */
    (void)nap;
    eciClearInput(v->h);
    {
        int added = ev_lang_takes_utf8(v->lang) ? eciAddTextUtf8(v->h, bytes, strlen(bytes), 0)
                                                : eciAddText(v->h, bytes);
        int ok = added && eciSynthesize(v->h);
        if (!ok) {
            int err = eciGetParam(v->h, RELOQ_ECI_LAST_ERROR);
            int stopped_by_us = v->stopped && (err == RELOQ_ECI_CALLBACK || err == RELOQ_ECI_CANCELLED);
            if (!stopped_by_us) {
                v->engine_error = err ? err : -1;
                v->engine_stage = eciGetParam(v->h, RELOQ_ECI_FAILURE_STAGE);
            }
        }
        eciSynchronize(v->h);
        eciClearInput(v->h);
        free(bytes);
        v->cb = NULL;
        if (v->stopped) return 1;
        return ok ? 0 : -1;
    }
}

#else /* !ELOQUENCE_ENGINE */

/* ======================================================================
 * THE STUB - a tone shaped by the eight parameters, the prosody and the rate
 * ======================================================================
 *
 * What each dial does to the tone, so every one of them is audible and measurable:
 *   pitch baseline     the tone's frequency: 80 Hz x 2^(pitch / 40)  (65 -> 247 Hz, 100 -> 452 Hz)
 *   gender             1 (female) raises it three semitones on top of that
 *   pitch fluctuation  a 5 Hz vibrato, depth 6 % x (fluctuation / 100)
 *   head size          the second harmonic's level: (1 - head / 100) x 0.5 (a big head = darker)
 *   roughness          amplitude jitter, (roughness / 100) x 30 %
 *   breathiness        added white noise, (breathiness / 100) x 15 % of full scale
 *   speed              the tone's length: 55 ms per letter or digit at speed 50, following the engine's
 *                      MEASURED curve (exponential, 49.6 units per e-fold - see ev_speed_units), so
 *                      units 100 is 2.7x shorter and 70 is 1.5x, exactly as the real engine does it
 *   volume             the level: 0.3 x (volume / 100) of full scale
 *   sample rate        the tone is generated at that rate (so 22050 gives twice the samples)
 * Prosody lands through ev_apply_prosody exactly as it will on the engine. The noise is a fixed-seed
 * generator, so the same request gives the same samples every time.
 */

static const ev_voice_params ev_stub_presets[EV_PRESETS] = {
    /* the eight presets as the openevv engine listed them (`evv -l`, 2026-09-22), "in the engine's own units":
       gender, head size, pitch, fluctuation, roughness, breathiness, speed, volume */
    { 0, 50, 65, 30,  0,  0, 50,  92 },  /* voice 1  Adult Male 1     Reed    */
    { 1, 50, 81, 30,  0, 50, 50, 100 },  /* voice 2  Adult Female 1   Shelley */
    { 1, 22, 93, 35,  0,  0, 50,  90 },  /* voice 3  Child 1          Bobby   */
    { 0, 89, 52, 43,  0,  0, 50,  93 },  /* voice 4  Adult Male 2     Rocko   */
    { 0, 50, 69, 34,  0,  0, 70,  92 },  /* voice 5  Adult Male 3     Glen    */
    { 1, 56, 89, 35,  0, 40, 70,  95 },  /* voice 6  Adult Female 2   Sandy   */
    { 1, 45, 68, 30,  3, 40, 50,  90 },  /* voice 7  Elderly Female 1 Grandma */
    { 0, 30, 61, 44, 18, 20, 50,  90 },  /* voice 8  Elderly Male 1   Grandpa */
};

struct ev_voice {
    int preset;
    int32_t lang;
};

int ev_engine_present(void) { return 0; }
const char *ev_engine_name(void) { return "stub"; }
const char *ev_engine_description(void) { return "stub tone generator (no speech engine linked)"; }
void ev_voice_engine_error(ev_voice *v, int *code, int *stage) { (void)v; if (code) *code = 0; if (stage) *stage = 0; }
void ev_voice_prime(ev_voice *v) { (void)v; }

ev_voice *ev_voice_open(int preset) { return ev_voice_open_lang(preset, EV_LANG_ENUS); }

ev_voice *ev_voice_open_lang(int preset, int32_t lang)
{
    ev_voice *v;
    if (preset < 1 || preset > EV_PRESETS || ev_lang_index(lang) < 0) return NULL;
    v = (ev_voice *)calloc(1, sizeof *v);
    if (!v) return NULL;
    v->preset = preset;
    v->lang = lang;
    return v;
}

void ev_voice_close(ev_voice *v) { free(v); }

/* The stub speaks no words, so it has no dictionary to put in force; the files are still parsed by
   ev_dict_configure (the root table) and ev_dict_count_entries, which is what `make test` checks. */
void ev_voice_dict_report(ev_voice *v, ev_dict_report *out)
{
    (void)v;
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->main_rc = out->abbr_rc = -1;
}

/* For the Mac test: the root entries the engine half would hand over for `text`. */
typedef struct { char *out; size_t room; int n; } ev_stub_root_ctx;
static int ev_stub_root_collect(const char *key, void *user)
{
    ev_stub_root_ctx *c = (ev_stub_root_ctx *)user;
    const char *val = ev_root_value(key);
    if (!val) return 0;
    if (strlen(c->out) + strlen(key) + strlen(val) + 3 < c->room) {
        strcat(c->out, key); strcat(c->out, "="); strcat(c->out, val); strcat(c->out, ";");
    }
    c->n++;
    return 1;
}
int ev_stub_root_matches(const char *text, char *out, int room)
{
    ev_stub_root_ctx c;
    if (!out || room <= 0) return 0;
    out[0] = 0;
    c.out = out; c.room = (size_t)room; c.n = 0;
    pthread_mutex_lock(&ev_dict_lock);
    ev_cur = &ev_slots[0];
    ev_each_word(text, ev_stub_root_collect, &c);
    pthread_mutex_unlock(&ev_dict_lock);
    return c.n;
}

int ev_voice_preset_params(ev_voice *v, ev_voice_params *out)
{
    if (!v || !out) return -1;
    *out = ev_stub_presets[v->preset - 1];
    return 0;
}

void ev_voice_engine_name(ev_voice *v, char *out, int room)
{
    if (!out || room <= 0) return;
    snprintf(out, (size_t)room, "Stub voice %d", v ? v->preset : 0);
}

int ev_voice_speak(ev_voice *v, const char *text, const ev_request *req, ev_pcm_fn cb, void *user)
{
    ev_voice_params eff;
    int chars, rate, total, made = 0;
    double hz, dur, amp, vib, h2, rough, breath;
    uint32_t seed = 0x9E3779B9u;
    int16_t chunk[1024];

    if (!v || !req || !cb) return -1;
    chars = ev_speakable_chars(text);
    if (chars == 0) return 0;                       /* nothing to say: no audio at all */
    if (!ev_sample_rate_supported(req->sample_rate)) return -1;
    rate = req->sample_rate;

    ev_apply_prosody(&req->voice, &req->prosody, &eff);

    hz = 80.0 * pow(2.0, eff.pitch_baseline / 40.0);
    if (eff.gender) hz *= pow(2.0, 3.0 / 12.0);
    dur = 0.055 * chars * exp(-(eff.speed - EV_STANDARD_SPEED) / EV_SPEED_UNITS_PER_EFOLD);
    if (dur < 0.12) dur = 0.12;
    if (dur > 6.0) dur = 6.0;
    amp = 0.3 * eff.volume / 100.0;
    vib = 0.06 * eff.pitch_fluctuation / 100.0;
    h2 = 0.5 * (1.0 - eff.head_size / 100.0);
    rough = 0.3 * eff.roughness / 100.0;
    breath = 0.15 * eff.breathiness / 100.0;
    total = (int)(dur * rate);

    {
        double phase = 0.0, fade_n = 0.010 * rate;
        int i = 0;
        while (i < total) {
            int n = total - i < 1024 ? total - i : 1024, k;
            for (k = 0; k < n; k++, i++) {
                double t = (double)i / rate;
                double f = hz * (1.0 + vib * sin(2 * M_PI * 5.0 * t));
                double env = 1.0;
                double s, noise, jitter;
                seed = seed * 1664525u + 1013904223u;
                noise = ((seed >> 8) / 8388608.0) - 1.0;      /* -1 ... 1 */
                seed = seed * 1664525u + 1013904223u;
                jitter = 1.0 + rough * (((seed >> 8) / 8388608.0) - 1.0);
                phase += 2 * M_PI * f / rate;
                if (i < fade_n) env = i / fade_n;
                if (total - i < fade_n) env = (total - i) / fade_n;
                s = (sin(phase) + h2 * sin(2 * phase)) / (1.0 + h2) * jitter + breath * noise;
                s *= amp * env;
                if (s > 1.0) s = 1.0;
                if (s < -1.0) s = -1.0;
                chunk[k] = (int16_t)(s * 32767.0);
            }
            made += n;
            if (cb(chunk, n, user) != 0) return 1;
        }
    }
    (void)made;
    return 0;
}

#endif /* ELOQUENCE_ENGINE */
