/*
 * po32_transfer — convert a Patternarium .mtpreset file to a PO-32 transfer WAV.
 *
 * Usage:
 *   ./po32_transfer <input.mtpreset> <output.wav>
 *
 * The .mtpreset provides 8 drum patches, 4 chained patterns (Triggers/Accents/Fills),
 * FillRate, tempo, and swing — all in Microtonic's native format.
 *
 * Frame sent: 16 PATCH packets (8 instruments × left+right) + 4 PATTERN packets + 1 STATE packet.
 */

#include "po32.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── helpers ──────────────────────────────────────────────── */

static char *read_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "error: cannot open '%s'\n", path);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    rewind(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    fread(buf, 1, (size_t)sz, fp);
    buf[sz] = '\0';
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static int write_wav(const char *path, const float *samples, size_t count, uint32_t rate) {
    FILE *fp = fopen(path, "wb");
    if (!fp) { fprintf(stderr, "error: cannot write '%s'\n", path); return -1; }
    uint32_t data_bytes  = (uint32_t)(count * 2u);
    uint32_t file_size   = 36 + data_bytes;
    uint16_t channels    = 1, bits = 16;
    uint32_t byte_rate   = rate * channels * (bits / 8);
    uint16_t block_align = channels * (bits / 8);
    uint16_t pcm_fmt     = 1;
    uint32_t fmt_size    = 16;
    fwrite("RIFF",     1, 4, fp); fwrite(&file_size,   4, 1, fp);
    fwrite("WAVEfmt ", 1, 8, fp); fwrite(&fmt_size,    4, 1, fp);
    fwrite(&pcm_fmt,   2, 1, fp); fwrite(&channels,    2, 1, fp);
    fwrite(&rate,      4, 1, fp); fwrite(&byte_rate,   4, 1, fp);
    fwrite(&block_align, 2, 1, fp); fwrite(&bits,      2, 1, fp);
    fwrite("data",     1, 4, fp); fwrite(&data_bytes,  4, 1, fp);
    for (size_t i = 0; i < count; i++) {
        float s = samples[i];
        if (s >  1.0f) s =  1.0f;
        if (s < -1.0f) s = -1.0f;
        int16_t v = (int16_t)(s * 32767.0f);
        fwrite(&v, 2, 1, fp);
    }
    fclose(fp);
    return 0;
}

/* ── .mtpreset parser ─────────────────────────────────────── */

/* Find the first occurrence of needle in [start, end). Returns NULL if not found. */
static const char *find_str(const char *start, const char *end, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return start;
    for (const char *p = start; p + nlen <= end; p++) {
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

/* Skip whitespace. */
static const char *skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

/*
 * Given a pointer just after an opening '{', find the matching '}'.
 * Returns pointer to the closing '}', or NULL if not found.
 */
static const char *find_close_brace(const char *p, const char *end) {
    int depth = 1;
    while (p < end) {
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (depth == 0) return p;
        }
        p++;
    }
    return NULL;
}

/*
 * Parse a top-level float field, handling both old ("Key = Value") and new
 * ("Key: \"Value with units\"") .mtpreset formats.
 */
static double parse_toplevel_float(const char *text, size_t len, const char *key, double def) {
    const char *end = text + len;
    char search[64];
    const char *p;

    snprintf(search, sizeof(search), "%s = ", key);
    p = find_str(text, end, search);
    if (!p) {
        snprintf(search, sizeof(search), "%s: ", key);
        p = find_str(text, end, search);
        if (!p) return def;
    }
    p += strlen(search);
    if (p < end && *p == '"') p++; /* skip opening quote */
    return strtod(p, NULL);
}

/*
 * Prepare a drum patch block for po32_patch_parse_mtdrum_text.
 *
 * Handles both formats:
 *   Old: "Key = Value"   → converted to "Key: Value"
 *   New: "Key: \"Value\"" → already acceptable; quotes are stripped by libpo32's trim
 *
 * In both formats, NEnvAtk/NEnvDcy appear before NEnvMod alphabetically, so the
 * parser's mode hint is set too late. We prepend "NEnvMod: VALUE\n" at the start
 * to establish the hint before processing the rest.
 *
 * Returns a malloc'd string (caller frees), or NULL on error.
 */
static char *convert_mtpreset_block_to_mtdrum(const char *block, size_t len) {
    /* Extra 64 bytes for optional NEnvMod preamble line */
    char *out = (char *)malloc(len + 64);
    if (!out) return NULL;

    size_t wi = 0;

    /* Find NEnvMod value, accepting both "NEnvMod = VALUE" and "NEnvMod: \"VALUE\"" */
    static const char nenvmod_eq[]    = "NEnvMod = ";
    static const char nenvmod_colon[] = "NEnvMod: ";
    const char *nm = NULL;
    for (size_t i = 0; i < len; i++) {
        if (i + sizeof(nenvmod_eq) - 1 <= len &&
                memcmp(block + i, nenvmod_eq, sizeof(nenvmod_eq) - 1) == 0) {
            nm = block + i + sizeof(nenvmod_eq) - 1;
            break;
        }
        if (i + sizeof(nenvmod_colon) - 1 <= len &&
                memcmp(block + i, nenvmod_colon, sizeof(nenvmod_colon) - 1) == 0) {
            nm = block + i + sizeof(nenvmod_colon) - 1;
            if (nm < block + len && *nm == '"') nm++; /* skip opening quote */
            break;
        }
    }
    if (nm) {
        const char *nm_end = nm;
        while (nm_end < block + len && *nm_end != '\r' && *nm_end != '\n' && *nm_end != '"')
            nm_end++;
        size_t nm_len = (size_t)(nm_end - nm);
        if (nm_len > 0 && nm_len < 40) {
            memcpy(out + wi, "NEnvMod: ", 9); wi += 9;
            memcpy(out + wi, nm, nm_len);     wi += nm_len;
            out[wi++] = '\n';
        }
    }

    size_t ri = 0;
    while (ri < len) {
        /* Replace " = " with ": " (old format only; new format already uses ": ") */
        if (ri + 3 <= len &&
            block[ri] == ' ' && block[ri+1] == '=' && block[ri+2] == ' ') {
            out[wi++] = ':';
            out[wi++] = ' ';
            ri += 3;
        } else {
            out[wi++] = block[ri++];
        }
    }
    out[wi] = '\0';
    return out;
}

/* ── Pattern data structures ──────────────────────────────── */

#define MTN_CHANNELS  8
#define MTN_STEPS     16
#define MTN_MAX_PAT  16   /* max patterns in a .mtpreset (a–p) */
#define MTN_PATTERNS  MTN_MAX_PAT

typedef struct {
    char triggers[MTN_STEPS + 1];
    char accents[MTN_STEPS + 1];
    char fills[MTN_STEPS + 1];
} mtn_channel_t;

typedef struct {
    mtn_channel_t channels[MTN_CHANNELS]; /* channels[0] = drum 1, ... */
    int length;
    int chained;
} mtn_pattern_t;

/* ── mtpreset data ────────────────────────────────────────── */

typedef struct {
    double tempo;
    double swing;
    double fill_rate;
    po32_patch_params_t patches[8];
    int    patch_count;
    mtn_pattern_t patterns[MTN_PATTERNS]; /* 4 patterns selected for PO-32 */
    int    num_patterns;
    int    active_pattern_idx; /* 0='a', 1='b', ... */
} mtpreset_t;

/*
 * Parse the DrumPatches section of .mtpreset.
 */
static int parse_mtpreset_patches(const char *text, size_t len, mtpreset_t *out) {
    const char *end = text + len;

    const char *dp_start = find_str(text, end, "DrumPatches: {");
    if (!dp_start) {
        fprintf(stderr, "error: 'DrumPatches: {' not found in .mtpreset\n");
        return -1;
    }
    dp_start += strlen("DrumPatches: {");

    const char *dp_end = find_close_brace(dp_start, end);
    if (!dp_end) {
        fprintf(stderr, "error: unclosed DrumPatches block\n");
        return -1;
    }

    out->patch_count = 0;

    for (int drum = 1; drum <= 8; drum++) {
        char tag[16];
        /* Accept both old ("1: {") and new ("\"1\": {") format drum tags */
        snprintf(tag, sizeof(tag), "\"%d\": {", drum);
        const char *block_start = find_str(dp_start, dp_end, tag);
        if (!block_start) {
            snprintf(tag, sizeof(tag), "%d: {", drum);
            block_start = find_str(dp_start, dp_end, tag);
        }
        if (!block_start) {
            fprintf(stderr, "warning: drum %d not found in DrumPatches\n", drum);
            po32_patch_params_zero(&out->patches[drum - 1]);
            continue;
        }
        block_start += strlen(tag);

        const char *block_end = find_close_brace(block_start, dp_end);
        if (!block_end) {
            fprintf(stderr, "warning: unclosed block for drum %d\n", drum);
            po32_patch_params_zero(&out->patches[drum - 1]);
            continue;
        }

        char *converted = convert_mtpreset_block_to_mtdrum(block_start,
                                                           (size_t)(block_end - block_start));
        if (!converted) {
            fprintf(stderr, "error: out of memory\n");
            return -1;
        }

        po32_status_t st = po32_patch_parse_mtdrum_text(
            converted, strlen(converted),
            &out->patches[drum - 1]);
        free(converted);

        if (st != PO32_OK) {
            fprintf(stderr, "warning: failed to parse drum %d patch (status %d)\n", drum, (int)st);
            po32_patch_params_zero(&out->patches[drum - 1]);
        } else {
            out->patch_count++;
        }
    }

    return 0;
}

/*
 * Extract a string field from a block, accepting both:
 *   Old format: "Key = Value\n"
 *   New format: "Key: \"Value\"\n"
 * Copies up to dst_len-1 chars of the value into dst (null-terminated).
 * Leading/trailing quotes are stripped.
 */
static void extract_string_field(const char *block, const char *end,
                                  const char *key, char *dst, size_t dst_len) {
    char search[32];
    const char *p;

    snprintf(search, sizeof(search), "%s = ", key);
    p = find_str(block, end, search);
    if (!p) {
        snprintf(search, sizeof(search), "%s: ", key);
        p = find_str(block, end, search);
        if (!p) { dst[0] = '\0'; return; }
    }
    p += strlen(search);
    while (p < end && (*p == ' ' || *p == '\t')) p++; /* skip alignment padding */
    if (p < end && *p == '"') p++; /* skip opening quote */
    size_t i = 0;
    while (p < end && *p != '\r' && *p != '\n' && *p != '"' && i < dst_len - 1) {
        dst[i++] = *p++;
    }
    dst[i] = '\0';
}

/*
 * Parse a single pattern block (e.g. "a: { ... }") for all 8 channels.
 */
static void parse_mtn_pattern_block(const char *block_start, const char *block_end,
                                     mtn_pattern_t *pat) {
    memset(pat, 0, sizeof(*pat));

    /* Chained and Length */
    {
        char val[32];
        extract_string_field(block_start, block_end, "Chained", val, sizeof(val));
        pat->chained = (strcmp(val, "true") == 0);
        extract_string_field(block_start, block_end, "Length", val, sizeof(val));
        pat->length = atoi(val);
        if (pat->length <= 0) pat->length = MTN_STEPS;
    }

    /* Channel sub-blocks: "N: { ... }" or "\"N\": { ... }" for N = 1..8 */
    for (int ch = 1; ch <= MTN_CHANNELS; ch++) {
        char tag[16];
        /* Try quoted form first (new format), then plain (old format) */
        snprintf(tag, sizeof(tag), "\"%d\": {", ch);
        const char *cb_start = find_str(block_start, block_end, tag);
        if (!cb_start) {
            snprintf(tag, sizeof(tag), "%d: {", ch);
            cb_start = find_str(block_start, block_end, tag);
        }
        if (!cb_start) continue;
        cb_start += strlen(tag);
        const char *cb_end = find_close_brace(cb_start, block_end);
        if (!cb_end) continue;

        mtn_channel_t *chan = &pat->channels[ch - 1];
        extract_string_field(cb_start, cb_end, "Triggers", chan->triggers, MTN_STEPS + 1);
        extract_string_field(cb_start, cb_end, "Accents",  chan->accents,  MTN_STEPS + 1);
        extract_string_field(cb_start, cb_end, "Fills",    chan->fills,    MTN_STEPS + 1);
    }
}

/*
 * Find and parse one named pattern block (e.g. letter 'a' = index 0) from the
 * Patterns section.  Returns 1 on success, 0 if not found.
 */
static int find_and_parse_pattern(const char *pat_sec, const char *pat_end,
                                   int letter_idx, mtn_pattern_t *pat_out) {
    static const char pat_letters[] = "abcdefghijklmnop";
    if (letter_idx < 0 || letter_idx >= MTN_MAX_PAT) return 0;
    char letter = pat_letters[letter_idx];

    /* Try progressively looser tag searches */
    char tag[16];
    const char *blk = NULL;
    if (!blk) {
        snprintf(tag, sizeof(tag), "\n\t\t%c: {", letter);
        blk = find_str(pat_sec, pat_end, tag);
    }
    if (!blk) {
        snprintf(tag, sizeof(tag), "\n\t%c: {", letter);
        blk = find_str(pat_sec, pat_end, tag);
    }
    if (!blk) {
        snprintf(tag, sizeof(tag), "\n%c: {", letter);
        blk = find_str(pat_sec, pat_end, tag);
    }
    if (!blk) {
        snprintf(tag, sizeof(tag), "%c: {", letter);
        blk = find_str(pat_sec, pat_end, tag);
    }
    if (!blk) return 0;

    const char *brace = strchr(blk, '{');
    if (!brace) return 0;
    brace++;
    const char *blk_end = find_close_brace(brace, pat_end);
    if (!blk_end) return 0;

    parse_mtn_pattern_block(brace, blk_end, pat_out);
    return 1;
}

/*
 * Parse patterns from the Patterns section.
 *
 * When chains are enabled: collect all patterns starting from 'a', following
 * Chained=true links.  Microtonic sends the full chain regardless of which
 * pattern is currently active.
 *
 * When no chains: send only the active pattern (matching Microtonic's single-
 * pattern transfer behaviour).
 */
static int parse_mtpreset_patterns_section(const char *text, size_t len, mtpreset_t *out, int active_idx) {
    const char *end = text + len;

    const char *pat_sec = find_str(text, end, "Patterns: {");
    if (!pat_sec) {
        fprintf(stderr, "warning: 'Patterns: {' not found in .mtpreset\n");
        out->num_patterns = 0;
        return 0;
    }
    pat_sec += strlen("Patterns: {");
    const char *pat_end = find_close_brace(pat_sec, end);
    if (!pat_end) {
        fprintf(stderr, "warning: unclosed Patterns block\n");
        out->num_patterns = 0;
        return 0;
    }

    out->num_patterns = 0;

    /* Phase 1: collect chain starting from 'a' */
    for (int letter_idx = 0; letter_idx < MTN_MAX_PAT && out->num_patterns < MTN_PATTERNS; letter_idx++) {
        if (!find_and_parse_pattern(pat_sec, pat_end, letter_idx,
                                    &out->patterns[out->num_patterns]))
            break;
        out->num_patterns++;
        if (!out->patterns[out->num_patterns - 1].chained)
            break; /* end of chain */
    }

    /* Phase 2: if only 'a' was found (unchained) and active is elsewhere, use active */
    if (out->num_patterns == 1 && active_idx != 0) {
        mtn_pattern_t active_pat;
        if (find_and_parse_pattern(pat_sec, pat_end, active_idx, &active_pat)) {
            out->patterns[0]  = active_pat;
            out->num_patterns = 1;
        }
    }

    return 0;
}

/* Return 0-based index of the active pattern (0='a', 1='b', ...).
 * Accepts both "Pattern = x" (old) and "Pattern: \"x\"" (new) format. */
static int parse_active_pattern_index(const char *text, size_t len) {
    const char *end = text + len;
    const char *p = find_str(text, end, "Pattern = ");
    if (p) {
        p += strlen("Pattern = ");
    } else {
        p = find_str(text, end, "Pattern: ");
        if (!p) return 0;
        p += strlen("Pattern: ");
    }
    while (p < end && (*p == ' ' || *p == '\t' || *p == '"')) p++;
    if (p >= end || *p < 'a' || *p > 'p') return 0;
    return (int)(*p - 'a');
}

static int parse_mtpreset(const char *text, size_t len, mtpreset_t *out) {
    memset(out, 0, sizeof(*out));
    out->tempo     = parse_toplevel_float(text, len, "Tempo",    120.0);
    out->swing     = parse_toplevel_float(text, len, "Swing",      0.0);
    out->fill_rate = parse_toplevel_float(text, len, "FillRate",   0.0);

    if (parse_mtpreset_patches(text, len, out) != 0)
        return -1;
    int active_idx = parse_active_pattern_index(text, len);
    out->active_pattern_idx = active_idx;
    parse_mtpreset_patterns_section(text, len, out, active_idx);
    return 0;
}

/* ── frame builder ────────────────────────────────────────── */

#define FRAME_BUF_SIZE (64 * 1024)

/*
 * Supported fill rates as per Microtonic's po32.pika source.
 * Index is the computed fill_rate; value is the PO-32 fill rate used.
 */
static const int supported_fill_rates[] = {
    0, 1, 2, 3, 4, 4, 6, 6, 8, 8, 8, 8, 8, 8, 8, 8, 8
};
#define SUPPORTED_FILL_RATES_LEN ((int)(sizeof(supported_fill_rates) / sizeof(supported_fill_rates[0])))

/*
 * Compute even/odd fill rates from the .mtpreset FillRate and Swing values,
 * matching Microtonic's formula:
 *   evenFillRate = SUPPORTED_FILL_RATES[round(fillRate / (1 + swing * 0.5))]
 *   oddFillRate  = SUPPORTED_FILL_RATES[round(fillRate / (1 - swing * 0.5))]
 *
 * The .mtpreset FillRate field stores the fill rate directly (the value that
 * Microtonic internally computes as pow(2, getParam('FillRate') * 2 + 1)).
 * No additional transformation is needed — use it as-is.
 * swing is in the range 0–100 (normalized = swing / 100).
 */
static void compute_fill_rates(double fill_rate_raw, double swing_pct,
                                uint8_t *out_even, uint8_t *out_odd) {
    double fill_rate   = fill_rate_raw;   /* .mtpreset stores fillRate directly */
    double swing_norm  = swing_pct / 100.0;
    double denom_even  = 1.0 + swing_norm * 0.5;
    double denom_odd   = 1.0 - swing_norm * 0.5;
    if (denom_odd < 0.1) denom_odd = 0.1; /* safety */

    int idx_even = (int)(fill_rate / denom_even + 0.5);
    int idx_odd  = (int)(fill_rate / denom_odd  + 0.5);
    if (idx_even < 0) idx_even = 0;
    if (idx_even >= SUPPORTED_FILL_RATES_LEN) idx_even = SUPPORTED_FILL_RATES_LEN - 1;
    if (idx_odd  < 0) idx_odd  = 0;
    if (idx_odd  >= SUPPORTED_FILL_RATES_LEN) idx_odd  = SUPPORTED_FILL_RATES_LEN - 1;

    *out_even = (uint8_t)supported_fill_rates[idx_even];
    *out_odd  = (uint8_t)supported_fill_rates[idx_odd];
}

/*
 * Build a PO-32 transfer frame from mtpreset data.
 * Returns frame length or 0 on error.
 */
static size_t build_frame(uint8_t *frame_buf, size_t frame_capacity,
                           const mtpreset_t *mt,
                           double tempo, double swing_pct) {
    po32_builder_t builder;
    po32_builder_init(&builder, frame_buf, frame_capacity);

    /* ── 1. Patch packets: instruments 1–8, LEFT then RIGHT side ── */
    for (int i = 0; i < 8; i++) {
        po32_patch_packet_t pkt;
        po32_packet_t       encoded;

        pkt.instrument = (uint8_t)(i + 1);
        pkt.params     = mt->patches[i];

        for (int side = 0; side < 2; side++) {
            pkt.side = (po32_patch_side_t)side;
            if (po32_packet_encode(PO32_TAG_PATCH, &pkt, &encoded) != PO32_OK) {
                fprintf(stderr, "error: failed to encode patch for instrument %d side %d\n", i + 1, side);
                return 0;
            }
            if (po32_builder_append(&builder, &encoded) != PO32_OK) {
                fprintf(stderr, "error: frame buffer too small (patches)\n");
                return 0;
            }
        }
    }

    /* ── 2. Pattern packets from .mtpreset Patterns section ── */
    /*
     * Microtonic's serializePattern logic (from po32.pika):
     *   - Channels loop from 8 down to 1 (lower channel overwrites higher for same lane/step)
     *   - Lane = (ch - 1) & 3 (ch 1,5 → lane 0; ch 2,6 → lane 1; etc.)
     *   - Secondary bit: ch >= 5 → instrument has 0x10 secondary flag
     *   - fill_rate: fills=='#' → use even/odd fill rate; else 1
     *   - accentBits: set for ANY channel with accents=='#' at that step
     */
    int num_patterns = (mt->num_patterns > 0) ? mt->num_patterns : 0;

    uint8_t even_fill, odd_fill;
    compute_fill_rates(mt->fill_rate, swing_pct, &even_fill, &odd_fill);

    for (int pat_idx = 0; pat_idx < num_patterns; pat_idx++) {
        po32_pattern_packet_t pattern;
        po32_pattern_init(&pattern, (uint8_t)pat_idx);

        const mtn_pattern_t *mpat = &mt->patterns[pat_idx];
        int steps = mpat->length > 0 ? mpat->length : MTN_STEPS;
        if (steps > MTN_STEPS) steps = MTN_STEPS;

        /*
         * lane_winner_accented[lane][step] = 1 if the winning channel (lowest ch)
         * at that lane/step was accented.  Updated every time set_trigger is called
         * (lower channel overwrites higher), so after the loop it reflects the winner.
         *
         * union_accent_bits is the OR of all triggered+accented channels' step bits,
         * matching Microtonic's accentBits accumulation.
         */
        int lane_winner_accented[PO32_PATTERN_LANE_COUNT][PO32_PATTERN_STEP_COUNT];
        memset(lane_winner_accented, 0, sizeof(lane_winner_accented));
        uint16_t union_accent_bits = 0;

        /* Process channels 8→1: lower channel wins on same lane/step */
        for (int ch = 8; ch >= 1; ch--) {
            const mtn_channel_t *mchan = &mpat->channels[ch - 1];
            uint8_t instrument = (uint8_t)ch;
            uint8_t lane = (uint8_t)((ch - 1) & 3);

            for (int s = 0; s < steps; s++) {
                if (mchan->triggers[s] != '#') continue;

                int has_fill   = (mchan->fills[s]   == '#');
                int has_accent = (mchan->accents[s]  == '#');

                /* fill_rate: use computed rate for fill steps, 1 otherwise */
                uint8_t fill = (uint8_t)(has_fill ? ((s & 1) ? odd_fill : even_fill) : 1);
                if (fill < 1) fill = 1;

                po32_pattern_set_trigger(&pattern, (uint8_t)s, instrument, fill);

                /* Track winner's accent for this lane/step */
                lane_winner_accented[lane][s] = has_accent;

                if (has_accent)
                    union_accent_bits |= (uint16_t)(1u << s);
            }
        }

        /*
         * Apply accents directly:
         *   - pattern.accent_bits  = union of all triggered+accented steps (all lanes)
         *   - per-trigger .accent  = 1 only for the WINNING channel's lane/step
         *
         * We cannot use po32_pattern_set_accent() because it sets .accent on ALL
         * active triggers at the step, not just the winning lane.  Instead we write
         * the fields directly using the same layout as po32_pattern_slot_index():
         *   index = lane * PO32_PATTERN_STEP_COUNT + step
         */
        pattern.accent_bits = union_accent_bits;
        for (int lane = 0; lane < PO32_PATTERN_LANE_COUNT; lane++) {
            for (int s = 0; s < steps; s++) {
                size_t idx = (size_t)lane * PO32_PATTERN_STEP_COUNT + (size_t)s;
                if (pattern.steps[idx].instrument != 0) {
                    pattern.steps[idx].accent = lane_winner_accented[lane][s];
                }
            }
        }

        /*
         * Microtonic sends morph=0xff (100% right) for every active trigger's
         * morph pair.  po32_pattern_set_trigger sets the default (morph=0x01),
         * so we override all non-empty slots here.
         */
        for (int lane = 0; lane < PO32_PATTERN_LANE_COUNT; lane++) {
            for (int s = 0; s < PO32_PATTERN_STEP_COUNT; s++) {
                size_t mi = (size_t)lane * PO32_PATTERN_STEP_COUNT + (size_t)s;
                if (pattern.steps[mi].instrument != 0) {
                    pattern.morph_lanes[mi].flag  = 0x80;
                    pattern.morph_lanes[mi].morph = 0xff;
                }
            }
        }

        po32_packet_t encoded;
        if (po32_packet_encode(PO32_TAG_PATTERN, &pattern, &encoded) != PO32_OK) {
            fprintf(stderr, "error: failed to encode pattern %d\n", pat_idx);
            return 0;
        }
        if (po32_builder_append(&builder, &encoded) != PO32_OK) {
            fprintf(stderr, "error: frame buffer too small (patterns)\n");
            return 0;
        }
    }

    /* ── 3. State packet ── */
    {
        po32_state_packet_t state;
        memset(&state, 0, sizeof(state));

        /* Microtonic sends morph=0xff (100% right) for all state morph pairs */
        for (size_t mi = 0; mi < PO32_STATE_MORPH_PAIR_COUNT; mi++) {
            state.morph_pairs[mi].flag  = 0x80;
            state.morph_pairs[mi].morph = 0xff;
        }

        int tempo_i = (int)(tempo + 0.5);
        if (tempo_i < 0)   tempo_i = 0;
        if (tempo_i > 255) tempo_i = 255;
        state.tempo = (uint8_t)tempo_i;

        /*
         * swing_times_12: round(swing_percent / 100 * 12).
         * Verified from Microtonic source: char(round(leftPreset.Swing * 12))
         * where leftPreset.Swing is in [0,1].
         */
        double swing_raw = swing_pct * 12.0 / 100.0;
        if (swing_raw < 0.0)   swing_raw = 0.0;
        if (swing_raw > 255.0) swing_raw = 255.0;
        state.swing_times_12 = (uint8_t)(swing_raw + 0.5);

        state.pattern_count = (size_t)num_patterns;
        for (int i = 0; i < num_patterns; i++)
            state.pattern_numbers[i] = (uint8_t)i;

        po32_packet_t encoded;
        if (po32_packet_encode(PO32_TAG_STATE, &state, &encoded) != PO32_OK) {
            fprintf(stderr, "error: failed to encode state packet\n");
            return 0;
        }
        if (po32_builder_append(&builder, &encoded) != PO32_OK) {
            fprintf(stderr, "error: frame buffer too small (state)\n");
            return 0;
        }
    }

    size_t frame_len = 0;
    if (po32_builder_finish(&builder, &frame_len) != PO32_OK) {
        fprintf(stderr, "error: failed to finish frame\n");
        return 0;
    }
    return frame_len;
}

/* ── WASM API ─────────────────────────────────────────────── */

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

static int    g_sample_count = 0;
static int    g_sample_rate  = 44100;
static float *g_samples      = NULL;

EMSCRIPTEN_KEEPALIVE
int po32_get_sample_count(void) { return g_sample_count; }

EMSCRIPTEN_KEEPALIVE
int po32_get_sample_rate(void) { return g_sample_rate; }

EMSCRIPTEN_KEEPALIVE
float *po32_generate(const char *mtpreset_text) {
    if (g_samples) { free(g_samples); g_samples = NULL; }
    g_sample_count = 0;

    size_t len = strlen(mtpreset_text);
    mtpreset_t mt;
    if (parse_mtpreset(mtpreset_text, len, &mt) != 0) return NULL;

    double tempo = mt.tempo;
    double swing = mt.swing;

    uint8_t *frame_buf = (uint8_t *)malloc(FRAME_BUF_SIZE);
    if (!frame_buf) return NULL;

    size_t frame_len = build_frame(frame_buf, FRAME_BUF_SIZE, &mt, tempo, swing);
    if (frame_len == 0) { free(frame_buf); return NULL; }

    size_t lead_silence  = (size_t)g_sample_rate / 2;  /* 500 ms */
    size_t tail_silence  = (size_t)g_sample_rate / 4;  /* 250 ms */
    size_t signal_count  = po32_render_sample_count(frame_len, (uint32_t)g_sample_rate);
    size_t total_count   = lead_silence + signal_count + tail_silence;
    float *samples = (float *)calloc(total_count, sizeof(float));
    if (!samples) { free(frame_buf); return NULL; }

    po32_render_dpsk_f32(frame_buf, frame_len, (uint32_t)g_sample_rate,
                         samples + lead_silence, signal_count);
    free(frame_buf);

    g_samples      = samples;
    g_sample_count = (int)total_count;
    return g_samples;
}

EMSCRIPTEN_KEEPALIVE
void po32_free_samples(void) {
    if (g_samples) { free(g_samples); g_samples = NULL; }
    g_sample_count = 0;
}

#endif /* __EMSCRIPTEN__ */

/* ── main ─────────────────────────────────────────────────── */

#ifndef __EMSCRIPTEN__
int main(int argc, char *argv[]) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <input.mtpreset> <output.wav>\n", argv[0]);
        return 1;
    }
    const char *mtpreset_path = argv[1];
    const char *wav_path      = argv[2];

    /* Read and parse .mtpreset */
    size_t mtpreset_len = 0;
    char *mtpreset_text = read_file(mtpreset_path, &mtpreset_len);
    if (!mtpreset_text) return 1;

    mtpreset_t mt;
    if (parse_mtpreset(mtpreset_text, mtpreset_len, &mt) != 0) {
        free(mtpreset_text); return 1;
    }
    printf("mtpreset: tempo=%.1f swing=%.2f%% fillrate=%.4f patches=%d patterns=%d (slots %c–%c)\n",
           mt.tempo, mt.swing, mt.fill_rate, mt.patch_count, mt.num_patterns,
           'a',
           'a' + mt.num_patterns - 1);

    double tempo = mt.tempo;
    double swing = mt.swing;

    free(mtpreset_text);

    /* Print fill rates */
    {
        uint8_t ef, of;
        compute_fill_rates(mt.fill_rate, swing, &ef, &of);
        printf("fills:    even=%d odd=%d\n", ef, of);
    }

    /* Build frame */
    uint8_t *frame_buf = (uint8_t *)malloc(FRAME_BUF_SIZE);
    if (!frame_buf) { fprintf(stderr, "error: out of memory\n"); return 1; }

    size_t frame_len = build_frame(frame_buf, FRAME_BUF_SIZE, &mt, tempo, swing);
    if (frame_len == 0) { free(frame_buf); return 1; }
    printf("frame:    %zu bytes\n", frame_len);

    /* Render to audio with silence padding (PO-32 needs time to enter receive mode) */
    const uint32_t sample_rate  = 44100;
    const size_t   lead_silence = sample_rate / 2;   /* 500 ms lead-in */
    const size_t   tail_silence = sample_rate / 4;   /* 250 ms tail */
    size_t signal_count = po32_render_sample_count(frame_len, sample_rate);
    size_t total_count  = lead_silence + signal_count + tail_silence;
    float *samples = (float *)calloc(total_count, sizeof(float)); /* calloc = zero-filled */
    if (!samples) { fprintf(stderr, "error: out of memory for audio\n"); free(frame_buf); return 1; }

    po32_render_dpsk_f32(frame_buf, frame_len, sample_rate,
                         samples + lead_silence, signal_count);
    free(frame_buf);

    printf("audio:    %zu samples (%.2f s at %u Hz, %.0fms lead + %.0fms signal + %.0fms tail)\n",
           total_count, (double)total_count / sample_rate, sample_rate,
           (double)lead_silence / sample_rate * 1000.0,
           (double)signal_count / sample_rate * 1000.0,
           (double)tail_silence / sample_rate * 1000.0);

    /* Write WAV */
    if (write_wav(wav_path, samples, total_count, sample_rate) != 0) {
        free(samples); return 1;
    }
    free(samples);

    printf("wrote:    %s\n", wav_path);
    return 0;
}
#endif /* !__EMSCRIPTEN__ */
