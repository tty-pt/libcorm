/*
 * htok.c — Native C HTOK v4 binary encoder and decoder for libcorm
 *
 * Implements corm_htok_pack and corm_htok_unpack:
 * - LEB128 varint encode / decode
 * - 1-byte triad packing (level 2-bit, lifecycle 3-bit, type 3-bit)
 * - 1-byte VarTag packing (field ID 5-bit, type tag 3-bit)
 * - Delta-compressed sorted citation arrays
 * - 16-byte raw UUID compression
 * - JSON parsing and serialization via <ttypt/stl_json.h>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <time.h>
#if defined(_WIN32) && !defined(timegm)
#define timegm _mkgmtime
#endif
#include <ttypt/stl_json.h>
#include "ttypt/corm.h"

/* --- LEB128 Varint Helpers --- */

static size_t htok_leb128_write(uint8_t *buf, uint64_t val) {
	size_t len = 0;
	do {
		uint8_t byte = (uint8_t)(val & 0x7F);
		val >>= 7;
		if (val != 0) {
			byte |= 0x80;
		}
		buf[len++] = byte;
	} while (val != 0);
	return len;
}

static size_t htok_leb128_read(const uint8_t *buf, size_t max_len, uint64_t *val) {
	uint64_t result = 0;
	size_t shift = 0;
	size_t i = 0;
	while (i < max_len) {
		uint8_t byte = buf[i++];
		result |= ((uint64_t)(byte & 0x7F)) << shift;
		if (!(byte & 0x80)) {
			*val = result;
			return i;
		}
		shift += 7;
		if (shift >= 64) return 0;
	}
	return 0;
}

/* --- UUID Helpers --- */

static int htok_uuid_from_str(const char *str, size_t len, uint8_t out[16]) {
	if (len != 36) return 0;
	if (str[8] != '-' || str[13] != '-' || str[18] != '-' || str[23] != '-') return 0;
	int hex_idx = 0;
	for (size_t i = 0; i < len; i++) {
		if (str[i] == '-') continue;
		char c = str[i];
		int val;
		if (c >= '0' && c <= '9') val = c - '0';
		else if (c >= 'a' && c <= 'f') val = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F') val = c - 'A' + 10;
		else return 0;

		if (hex_idx % 2 == 0) {
			out[hex_idx / 2] = (uint8_t)(val << 4);
		} else {
			out[hex_idx / 2] |= (uint8_t)val;
		}
		hex_idx++;
	}
	return (hex_idx == 32) ? 1 : 0;
}

static void htok_uuid_to_str(const uint8_t bytes[16], char out[37]) {
	static const char hex[] = "0123456789abcdef";
	int p = 0;
	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			out[p++] = '-';
		}
		out[p++] = hex[(bytes[i] >> 4) & 0x0F];
		out[p++] = hex[bytes[i] & 0x0F];
	}
	out[36] = '\0';
}

/* --- Dynamic Buffer --- */

typedef struct {
	uint8_t *data;
	size_t len;
	size_t cap;
} htok_buf_t;

static void htok_buf_init(htok_buf_t *b) {
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
}

static int htok_buf_grow(htok_buf_t *b, size_t needed) {
	if (b->len + needed <= b->cap) return 1;
	size_t new_cap = b->cap ? b->cap * 2 : 256;
	while (new_cap < b->len + needed) new_cap *= 2;
	uint8_t *p = realloc(b->data, new_cap);
	if (!p) return 0;
	b->data = p;
	b->cap = new_cap;
	return 1;
}

static int htok_buf_append(htok_buf_t *b, const void *data, size_t len) {
	if (!htok_buf_grow(b, len)) return 0;
	memcpy(b->data + b->len, data, len);
	b->len += len;
	return 1;
}

static int htok_buf_append_byte(htok_buf_t *b, uint8_t byte) {
	return htok_buf_append(b, &byte, 1);
}

static int htok_buf_append_varint(htok_buf_t *b, uint64_t val) {
	uint8_t tmp[10];
	size_t n = htok_leb128_write(tmp, val);
	return htok_buf_append(b, tmp, n);
}

/* --- Known Field Mapping --- */

static const struct {
	const char *name;
	uint8_t id;
} CORM_HTOK_FIELDS[] = {
	{"text", 0},
	{"tags", 1},
	{"ctx_proj", 2},
	{"ctx_sub", 3},
	{"ctx_mod", 4},
	{"ctx_path", 5},
	{"ctx_subj", 6},
	{"ctx_grid", 7},
	{"ep_req", 8},
	{"ep_prob", 9},
	{"ep_out", 10},
	{"ep_find", 11},
	{"ep_unres", 12},
	{"ep_diff", 13},
	{"ep_step", 14},
	{"ep_obs", 15},
	{"ep_eid", 16},
	{"ep_app", 17},
	{"ep_sid", 18},
	{"ep_sfl", 19},
	{"ep_lid", 20},
	{"ep_rid", 21},
	{"ep_tid", 22},
	{"ep_env", 23},
	{"util", 24},
	{"hist", 25},
	{"ep_pr", 26},
	{"ep_ap", 27},
	{"standing", 28},
	{NULL, 0}
};

static int htok_field_id_by_name(const char *name) {
	for (int i = 0; CORM_HTOK_FIELDS[i].name; i++) {
		if (!strcmp(CORM_HTOK_FIELDS[i].name, name)) {
			return CORM_HTOK_FIELDS[i].id;
		}
	}
	return -1;
}

static const char *htok_field_name_by_id(uint8_t id) {
	for (int i = 0; CORM_HTOK_FIELDS[i].name; i++) {
		if (CORM_HTOK_FIELDS[i].id == id) {
			return CORM_HTOK_FIELDS[i].name;
		}
	}
	return NULL;
}

/* --- stl_json Lookup Helpers --- */

static const char *json_find_str(const stl_json_t *obj, const char *key) {
	return stl_json_obj_get_str(obj, key);
}

static double json_find_num(const stl_json_t *obj, const char *key, double def) {
	stl_json_t *v = stl_json_obj_get(obj, key);
	if (v && (v->type == STL_JSON_INT || v->type == STL_JSON_DOUBLE))
		return stl_json_get_double(v);
	return def;
}

static int json_find_bool(const stl_json_t *obj, const char *key, int def) {
	stl_json_t *v = stl_json_obj_get(obj, key);
	return (v && v->type == STL_JSON_BOOL) ? (v->u.b ? 1 : 0) : def;
}

/* --- Plain UTF-8 String Builder (for newline-joined HTOK fields) --- */

typedef struct {
	char *data;
	size_t len;
	size_t cap;
} strbuf_t;

static void strbuf_init(strbuf_t *sb) {
	sb->data = NULL;
	sb->len = 0;
	sb->cap = 0;
}

static void strbuf_free(strbuf_t *sb) {
	free(sb->data);
	sb->data = NULL;
	sb->len = 0;
	sb->cap = 0;
}

static int strbuf_append(strbuf_t *sb, const char *s, size_t len) {
	if (sb->len + len + 1 > sb->cap) {
		size_t ncap = sb->cap ? sb->cap * 2 : 256;
		while (ncap < sb->len + len + 1) ncap *= 2;
		char *p = realloc(sb->data, ncap);
		if (!p) return 0;
		sb->data = p;
		sb->cap = ncap;
	}
	memcpy(sb->data + sb->len, s, len);
	sb->len += len;
	sb->data[sb->len] = '\0';
	return 1;
}

static int strbuf_puts(strbuf_t *sb, const char *s) {
	return strbuf_append(sb, s, strlen(s));
}

/* --- Field Entry for Packing --- */

typedef struct {
	char *name;
	uint8_t type_tag;
	uint8_t *data;
	size_t len;
} field_entry_t;

/* Compare function for sorting uint64_t ascending */
static int cmp_u64(const void *a, const void *b) {
	uint64_t va = *(const uint64_t *)a;
	uint64_t vb = *(const uint64_t *)b;
	return (va > vb) - (va < vb);
}

static void add_field_str(field_entry_t *fields, size_t *count, const char *fname, const char *sval) {
	if (sval && sval[0] && *count < 64) {
		fields[*count].name = strdup(fname);
		fields[*count].type_tag = CORM_HTOK_TYPE_UTF8;
		fields[*count].len = strlen(sval);
		fields[*count].data = (uint8_t *)strdup(sval);
		(*count)++;
	}
}

static field_entry_t *get_field(field_entry_t *fields, size_t count, const char *fname) {
	for (size_t i = 0; i < count; i++) {
		if (!strcmp(fields[i].name, fname)) return &fields[i];
	}
	return NULL;
}

/* --- corm_htok_pack Implementation --- */

int corm_htok_pack(const char *json_str, size_t json_len, uint8_t **out_bytes, size_t *out_len) {
	if (!json_str || !out_bytes || !out_len) return -1;
	if (json_len == 0) json_len = strlen(json_str);

	stl_json_t *root = stl_json_parse_len(json_str, json_len);
	if (!root || root->type != STL_JSON_OBJECT) {
		stl_json_free(root);
		return -2;
	}

	/* 1. Level */
	const char *lvl_s = json_find_str(root, "level");
	if (!lvl_s) lvl_s = json_find_str(root, "l");
	uint8_t level = 2; /* L2 */
	if (lvl_s) {
		if (!strcmp(lvl_s, "L0")) level = 0;
		else if (!strcmp(lvl_s, "L1")) level = 1;
		else if (!strcmp(lvl_s, "L2")) level = 2;
		else if (!strcmp(lvl_s, "L3")) level = 3;
	}

	/* 2. Lifecycle */
	const char *lc_s = json_find_str(root, "lifecycle");
	if (!lc_s) lc_s = json_find_str(root, "c");
	uint8_t lifecycle = 3; /* supported */
	if (lc_s) {
		if (!strcmp(lc_s, "observed")) lifecycle = 0;
		else if (!strcmp(lc_s, "hypothesized")) lifecycle = 1;
		else if (!strcmp(lc_s, "tested")) lifecycle = 2;
		else if (!strcmp(lc_s, "supported")) lifecycle = 3;
		else if (!strcmp(lc_s, "contradicted")) lifecycle = 4;
		else if (!strcmp(lc_s, "superseded")) lifecycle = 5;
	}

	/* 3. Type */
	const char *t_s = json_find_str(root, "type");
	if (!t_s) t_s = json_find_str(root, "t");
	uint8_t type = 5; /* note */
	if (t_s) {
		if (!strcmp(t_s, "episode")) type = 0;
		else if (!strcmp(t_s, "investigation")) type = 1;
		else if (!strcmp(t_s, "decision")) type = 2;
		else if (!strcmp(t_s, "invariant")) type = 3;
		else if (!strcmp(t_s, "pattern")) type = 4;
		else if (!strcmp(t_s, "note")) type = 5;
	}

	/* 4. Timestamp */
	uint32_t ts = 0;
	const char *date_s = json_find_str(root, "timestamp");
	if (!date_s) date_s = json_find_str(root, "date");
	if (date_s && *date_s) {
		struct tm tm_val;
		memset(&tm_val, 0, sizeof(tm_val));
		int y = 0, m = 0, d = 0, h = 12, min = 0, sec = 0;
		if (sscanf(date_s, "%d-%d-%dT%d:%d:%d", &y, &m, &d, &h, &min, &sec) >= 3 ||
		    sscanf(date_s, "%d-%d-%d", &y, &m, &d) == 3) {
			tm_val.tm_year = y - 1900;
			tm_val.tm_mon = m - 1;
			tm_val.tm_mday = d;
			tm_val.tm_hour = h;
			tm_val.tm_min = min;
			tm_val.tm_sec = sec;
			time_t t = timegm(&tm_val);
			if (t > 0) ts = (uint32_t)t;
		}
	}
	if (ts == 0) ts = (uint32_t)time(NULL);

	/* 5. Flags, supersedes, evidence */
	uint8_t flags = 0;
	uint64_t supersedes = 0;
	uint64_t supersededBy = 0;

	double sup_n = json_find_num(root, "supersedes", 0);
	if (sup_n == 0) sup_n = json_find_num(root, "p", 0);
	if (sup_n > 0) {
		flags |= CORM_HTOK_FLAG_HAS_SUPERSEDES;
		supersedes = (uint64_t)sup_n;
	}

	double supby_n = json_find_num(root, "supersededBy", 0);
	if (supby_n == 0) supby_n = json_find_num(root, "b", 0);
	if (supby_n > 0) {
		flags |= CORM_HTOK_FLAG_HAS_SUPERSEDED_BY;
		supersededBy = (uint64_t)supby_n;
	}

	int is_anchor = json_find_bool(root, "isAnchor", 0);
	if (!is_anchor) is_anchor = json_find_bool(root, "anchor", 0);
	int standing = json_find_bool(root, "standing", 0);
	if (!standing) standing = json_find_bool(root, "st", 0);
	if (type == 3) standing = 1;
	if (is_anchor || standing) flags |= CORM_HTOK_FLAG_IS_ANCHOR;

	/* Evidence array */
	stl_json_t *e_val = stl_json_obj_get(root, "evidence");
	if (!e_val) e_val = stl_json_obj_get(root, "e");
	uint64_t *ev_arr = NULL;
	size_t ev_count = 0;
	if (e_val && e_val->type == STL_JSON_ARRAY && stl_json_arr_len(e_val) > 0) {
		size_t n = stl_json_arr_len(e_val);
		ev_arr = malloc(n * sizeof(uint64_t));
		if (ev_arr) {
			for (size_t i = 0; i < n; i++) {
				stl_json_t *it = stl_json_arr_get(e_val, i);
				if (it && (it->type == STL_JSON_INT || it->type == STL_JSON_DOUBLE)) {
					double v = stl_json_get_double(it);
					if (v > 0) ev_arr[ev_count++] = (uint64_t)stl_json_get_int64(it);
				}
			}
			if (ev_count > 0) {
				qsort(ev_arr, ev_count, sizeof(uint64_t), cmp_u64);
				flags |= CORM_HTOK_FLAG_HAS_EVIDENCE;
			} else {
				free(ev_arr);
				ev_arr = NULL;
			}
		}
	}

	/* 6. Collect Fields */
	field_entry_t fields[64];
	size_t field_count = 0;

	#define ADD_FIELD_STR(fname, sval) add_field_str(fields, &field_count, fname, sval)

	#define ADD_FIELD_ARR(fname, jarr) do { \
		if ((jarr) && (jarr)->type == STL_JSON_ARRAY && stl_json_arr_len(jarr) > 0 && field_count < 64) { \
			strbuf_t sb; strbuf_init(&sb); \
			size_t an = stl_json_arr_len(jarr); \
			for (size_t ai = 0; ai < an; ai++) { \
				const char *s = stl_json_get_str(stl_json_arr_get((jarr), ai)); \
				if (s) { \
					if (ai > 0) strbuf_append(&sb, "\n", 1); \
					strbuf_puts(&sb, s); \
				} \
			} \
			if (sb.len > 0) { \
				fields[field_count].name = strdup(fname); \
				fields[field_count].type_tag = CORM_HTOK_TYPE_UTF8; \
				fields[field_count].len = sb.len; \
				fields[field_count].data = (uint8_t *)sb.data; \
				field_count++; \
			} else { strbuf_free(&sb); } \
		} \
	} while (0)

	/* Searchable text (summary) */
	const char *summary = json_find_str(root, "summary");
	if (!summary) summary = json_find_str(root, "s");
	if (!summary) summary = json_find_str(root, "text");

	stl_json_t *ep = stl_json_obj_get(root, "episode");
	if (!ep) ep = stl_json_obj_get(root, "ep");

	if (!summary && ep) {
		summary = json_find_str(ep, "problem");
		if (!summary) summary = json_find_str(ep, "p");
		if (!summary) summary = json_find_str(ep, "request");
		if (!summary) summary = json_find_str(ep, "q");
	}
	ADD_FIELD_STR("text", summary);

	if (standing) {
		ADD_FIELD_STR("standing", "1");
	}

	/* Tags */
	stl_json_t *tags = stl_json_obj_get(root, "tags");
	if (!tags) tags = stl_json_obj_get(root, "g");
	ADD_FIELD_ARR("tags", tags);

	/* Context */
	stl_json_t *ctx = stl_json_obj_get(root, "context");
	if (!ctx) ctx = stl_json_obj_get(root, "x");
	if (ctx && ctx->type == STL_JSON_OBJECT) {
		const char *cp = json_find_str(ctx, "project");
		if (!cp) cp = json_find_str(ctx, "p");
		ADD_FIELD_STR("ctx_proj", cp);

		const char *cs = json_find_str(ctx, "subsystem");
		if (!cs) cs = json_find_str(ctx, "s");
		ADD_FIELD_STR("ctx_sub", cs);

		const char *cm = json_find_str(ctx, "module");
		if (!cm) cm = json_find_str(ctx, "m");
		ADD_FIELD_STR("ctx_mod", cm);

		const char *cpt = json_find_str(ctx, "path");
		if (!cpt) cpt = json_find_str(ctx, "pt");
		ADD_FIELD_STR("ctx_path", cpt);

		const char *csub = json_find_str(ctx, "subject");
		if (!csub) csub = json_find_str(ctx, "sub");
		ADD_FIELD_STR("ctx_subj", csub);

		stl_json_t *cgd = stl_json_obj_get(ctx, "grid");
		if (!cgd) cgd = stl_json_obj_get(ctx, "gd");
		if (cgd && cgd->type == STL_JSON_OBJECT) {
			double gx = json_find_num(cgd, "x", 0);
			double gy = json_find_num(cgd, "y", 0);
			char gbuf[64];
			stl_json_t *gz = stl_json_obj_get(cgd, "z");
			if (gz && (gz->type == STL_JSON_INT || gz->type == STL_JSON_DOUBLE)) {
				snprintf(gbuf, sizeof(gbuf), "%g,%g,%g", gx, gy, stl_json_get_double(gz));
			} else {
				snprintf(gbuf, sizeof(gbuf), "%g,%g", gx, gy);
			}
			ADD_FIELD_STR("ctx_grid", gbuf);
		}
	}

	/* Episode */
	if (ep && ep->type == STL_JSON_OBJECT) {
		const char *ep_req = json_find_str(ep, "request");
		if (!ep_req) ep_req = json_find_str(ep, "q");
		ADD_FIELD_STR("ep_req", ep_req);

		const char *ep_prob = json_find_str(ep, "problem");
		if (!ep_prob) ep_prob = json_find_str(ep, "p");
		ADD_FIELD_STR("ep_prob", ep_prob);

		const char *ep_out = json_find_str(ep, "outcome");
		if (!ep_out) ep_out = json_find_str(ep, "o");
		ADD_FIELD_STR("ep_out", ep_out);

		stl_json_t *finds = stl_json_obj_get(ep, "findings");
		if (!finds) finds = stl_json_obj_get(ep, "f");
		ADD_FIELD_ARR("ep_find", finds);

		stl_json_t *unres = stl_json_obj_get(ep, "unresolved");
		if (!unres) unres = stl_json_obj_get(ep, "u");
		ADD_FIELD_ARR("ep_unres", unres);

		stl_json_t *diffs = stl_json_obj_get(ep, "diffs");
		if (!diffs) diffs = stl_json_obj_get(ep, "d");
		ADD_FIELD_ARR("ep_diff", diffs);

		stl_json_t *steps = stl_json_obj_get(ep, "steps");
		if (!steps) steps = stl_json_obj_get(ep, "st");
		ADD_FIELD_ARR("ep_step", steps);

		stl_json_t *obs = stl_json_obj_get(ep, "observations");
		if (!obs) obs = stl_json_obj_get(ep, "ob");
		ADD_FIELD_ARR("ep_obs", obs);

		stl_json_t *eids = stl_json_obj_get(ep, "eventIds");
		if (!eids) eids = stl_json_obj_get(ep, "ei");
		ADD_FIELD_ARR("ep_eid", eids);

		/* Approaches */
		stl_json_t *apps = stl_json_obj_get(ep, "approaches");
		if (!apps) apps = stl_json_obj_get(ep, "a");
		if (apps && apps->type == STL_JSON_ARRAY && stl_json_arr_len(apps) > 0 && field_count < 64) {
			strbuf_t sb; strbuf_init(&sb);
			size_t an = stl_json_arr_len(apps);
			for (size_t ai = 0; ai < an; ai++) {
				stl_json_t *item = stl_json_arr_get(apps, ai);
				if (item && item->type == STL_JSON_OBJECT) {
					const char *outc = json_find_str(item, "outcome");
					if (!outc) outc = json_find_str(item, "o");
					const char *appr = json_find_str(item, "approach");
					if (!appr) appr = json_find_str(item, "a");
					const char *reas = json_find_str(item, "reason");
					if (!reas) reas = json_find_str(item, "r");

					if (ai > 0) strbuf_append(&sb, "\n", 1);
					strbuf_puts(&sb, outc ? outc : "worked");
					strbuf_append(&sb, "\t", 1);
					strbuf_puts(&sb, appr ? appr : "");
					strbuf_append(&sb, "\t", 1);
					strbuf_puts(&sb, reas ? reas : "");
				}
			}
			if (sb.len > 0) {
				fields[field_count].name = strdup("ep_app");
				fields[field_count].type_tag = CORM_HTOK_TYPE_UTF8;
				fields[field_count].len = sb.len;
				fields[field_count].data = (uint8_t *)sb.data;
				field_count++;
			} else { strbuf_free(&sb); }
		}

		/* Session ID (UUID compression) */
		const char *sid = json_find_str(ep, "sessionId");
		if (!sid) sid = json_find_str(ep, "s");
		if (sid && *sid && field_count < 64) {
			uint8_t ubytes[16];
			if (htok_uuid_from_str(sid, strlen(sid), ubytes)) {
				fields[field_count].name = strdup("ep_sid");
				fields[field_count].type_tag = CORM_HTOK_TYPE_UUID;
				fields[field_count].len = 16;
				fields[field_count].data = malloc(16);
				if (fields[field_count].data) memcpy(fields[field_count].data, ubytes, 16);
				field_count++;
			} else {
				ADD_FIELD_STR("ep_sid", sid);
			}
		}

		const char *sfl = json_find_str(ep, "sessionFile");
		if (!sfl) sfl = json_find_str(ep, "sf");
		ADD_FIELD_STR("ep_sfl", sfl);

		const char *lid = json_find_str(ep, "leafId");
		if (!lid) lid = json_find_str(ep, "l");
		ADD_FIELD_STR("ep_lid", lid);

		const char *rid = json_find_str(ep, "runId");
		if (!rid) rid = json_find_str(ep, "r");
		ADD_FIELD_STR("ep_rid", rid);

		const char *tid = json_find_str(ep, "toolCallId");
		if (!tid) tid = json_find_str(ep, "t");
		ADD_FIELD_STR("ep_tid", tid);

		const char *principle = json_find_str(ep, "principle");
		if (!principle) principle = json_find_str(ep, "pr");
		ADD_FIELD_STR("ep_pr", principle);

		const char *applicability = json_find_str(ep, "applicability");
		if (!applicability) applicability = json_find_str(ep, "ap");
		ADD_FIELD_STR("ep_ap", applicability);
	}

	/* 7. Encode Binary Container */
	htok_buf_t out;
	htok_buf_init(&out);

	/* Magic: 4B ("HTOK" little-endian: 0x4b, 0x4f, 0x54, 0x48) */
	htok_buf_append_byte(&out, 0x4b);
	htok_buf_append_byte(&out, 0x4f);
	htok_buf_append_byte(&out, 0x54);
	htok_buf_append_byte(&out, 0x48);

	/* Version: 2B (4 in LE) */
	htok_buf_append_byte(&out, 4);
	htok_buf_append_byte(&out, 0);

	/* Timestamp: 4B LE */
	htok_buf_append_byte(&out, (uint8_t)(ts & 0xff));
	htok_buf_append_byte(&out, (uint8_t)((ts >> 8) & 0xff));
	htok_buf_append_byte(&out, (uint8_t)((ts >> 16) & 0xff));
	htok_buf_append_byte(&out, (uint8_t)((ts >> 24) & 0xff));

	/* Triad: 1B */
	uint8_t triad = (uint8_t)(((level & 0x03) << 6) | ((lifecycle & 0x07) << 3) | (type & 0x07));
	htok_buf_append_byte(&out, triad);

	/* Flags: 1B */
	htok_buf_append_byte(&out, flags);

	/* Supersedes varint */
	if (flags & CORM_HTOK_FLAG_HAS_SUPERSEDES) {
		htok_buf_append_varint(&out, supersedes);
	}

	/* SupersededBy varint */
	if (flags & CORM_HTOK_FLAG_HAS_SUPERSEDED_BY) {
		htok_buf_append_varint(&out, supersededBy);
	}

	/* Evidence delta-citations */
	if (flags & CORM_HTOK_FLAG_HAS_EVIDENCE) {
		htok_buf_append_varint(&out, ev_count);
		if (ev_count > 0) {
			htok_buf_append_varint(&out, ev_arr[0]);
			for (size_t i = 1; i < ev_count; i++) {
				uint64_t delta = ev_arr[i] - ev_arr[i - 1];
				htok_buf_append_varint(&out, delta);
			}
		}
	}

	/* Field count varint */
	htok_buf_append_varint(&out, field_count);

	/* Fields */
	for (size_t i = 0; i < field_count; i++) {
		field_entry_t *f = &fields[i];
		int fid = htok_field_id_by_name(f->name);
		uint8_t var_tag;
		if (fid >= 0 && fid < 31) {
			var_tag = (uint8_t)(((fid & 0x1f) << 3) | (f->type_tag & 0x07));
			htok_buf_append_byte(&out, var_tag);
		} else {
			var_tag = (uint8_t)((31 << 3) | (f->type_tag & 0x07));
			htok_buf_append_byte(&out, var_tag);
			size_t nlen = strlen(f->name);
			htok_buf_append_byte(&out, (uint8_t)nlen);
			htok_buf_append(&out, f->name, nlen);
		}

		htok_buf_append_varint(&out, f->len);
		htok_buf_append(&out, f->data, f->len);
	}

	/* Trailer: 0xaa */
	htok_buf_append_byte(&out, 0xaa);

	/* Cleanup */
	for (size_t i = 0; i < field_count; i++) {
		free(fields[i].name);
		free(fields[i].data);
	}
	free(ev_arr);
	stl_json_free(root);

	*out_bytes = out.data;
	*out_len = out.len;
	return 0;
}

static corm_htok_tok_decoder_fn g_htok_tok_decoder = NULL;

void corm_htok_set_tok_decoder(corm_htok_tok_decoder_fn fn) {
	g_htok_tok_decoder = fn;
}

/* --- corm_htok_unpack Implementation --- */

int corm_htok_unpack(const uint8_t *bytes, size_t len, char **out_json, size_t *out_json_len) {
	if (!bytes || !out_json || !out_json_len) return -1;
	if (len < 12) return -2;

	/* Check Magic */
	uint32_t magic = ((uint32_t)bytes[0]) |
	                (((uint32_t)bytes[1]) << 8) |
	                (((uint32_t)bytes[2]) << 16) |
	                (((uint32_t)bytes[3]) << 24);
	if (magic != CORM_HTOK_MAGIC && strncmp((const char *)bytes, "HTOK", 4) != 0) {
		return -3;
	}

	uint16_t version = ((uint16_t)bytes[4]) | (((uint16_t)bytes[5]) << 8);
	if (version < 1 || version > 4) return -4;

	uint32_t ts = ((uint32_t)bytes[6]) |
	              (((uint32_t)bytes[7]) << 8) |
	              (((uint32_t)bytes[8]) << 16) |
	              (((uint32_t)bytes[9]) << 24);

	uint8_t triad = bytes[10];
	uint8_t flags = bytes[11];

	uint8_t level_idx = (triad >> 6) & 0x03;
	uint8_t lc_idx = (triad >> 3) & 0x07;
	uint8_t type_idx = triad & 0x07;

	static const char *LEVELS[] = {"L0", "L1", "L2", "L3"};
	static const char *LIFECYCLES[] = {"observed", "hypothesized", "tested", "supported", "contradicted", "superseded"};
	static const char *TYPES[] = {"episode", "investigation", "decision", "invariant", "pattern", "note"};

	const char *level = (level_idx < 4) ? LEVELS[level_idx] : "L2";
	const char *lifecycle = (lc_idx < 6) ? LIFECYCLES[lc_idx] : "supported";
	const char *type = (type_idx < 6) ? TYPES[type_idx] : "note";

	size_t offset = 12;
	uint64_t supersedes = 0;
	uint64_t supersededBy = 0;
	uint64_t *evidence = NULL;
	size_t evid_count = 0;

	if (flags & CORM_HTOK_FLAG_HAS_SUPERSEDES) {
		size_t nr = htok_leb128_read(bytes + offset, len - offset, &supersedes);
		if (!nr) return -5;
		offset += nr;
	}

	if (flags & CORM_HTOK_FLAG_HAS_SUPERSEDED_BY) {
		size_t nr = htok_leb128_read(bytes + offset, len - offset, &supersededBy);
		if (!nr) return -6;
		offset += nr;
	}

	if (flags & CORM_HTOK_FLAG_HAS_EVIDENCE) {
		uint64_t c = 0;
		size_t nr = htok_leb128_read(bytes + offset, len - offset, &c);
		if (!nr) return -7;
		offset += nr;
		evid_count = (size_t)c;
		if (evid_count > 0) {
			evidence = malloc(evid_count * sizeof(uint64_t));
			if (!evidence) return -8;
			uint64_t base = 0;
			nr = htok_leb128_read(bytes + offset, len - offset, &base);
			if (!nr) { free(evidence); return -9; }
			offset += nr;
			evidence[0] = base;
			for (size_t i = 1; i < evid_count && offset < len; i++) {
				uint64_t delta = 0;
				nr = htok_leb128_read(bytes + offset, len - offset, &delta);
				if (!nr) break;
				offset += nr;
				base += delta;
				evidence[i] = base;
			}
		}
	}

	uint64_t raw_fc = 0;
	size_t fnr = htok_leb128_read(bytes + offset, len - offset, &raw_fc);
	if (!fnr) { free(evidence); return -10; }
	offset += fnr;
	size_t field_count = (size_t)raw_fc;

	field_entry_t fields[64];
	size_t parsed_fields = 0;

	for (size_t f = 0; f < field_count && offset < len; f++) {
		uint8_t var_tag = bytes[offset++];
		uint8_t field_id = (var_tag >> 3) & 0x1F;
		uint8_t type_tag = var_tag & 0x07;

		char name_buf[64] = {0};
		if (field_id == 31) {
			if (offset >= len) break;
			uint8_t nlen = bytes[offset++];
			if (offset + nlen > len) break;
			size_t copy_len = (nlen < sizeof(name_buf) - 1) ? nlen : sizeof(name_buf) - 1;
			memcpy(name_buf, bytes + offset, copy_len);
			offset += nlen;
		} else {
			const char *kn = htok_field_name_by_id(field_id);
			if (kn) snprintf(name_buf, sizeof(name_buf), "%s", kn);
			else snprintf(name_buf, sizeof(name_buf), "f_%u", field_id);
		}

		uint64_t dlen = 0;
		size_t dnr = htok_leb128_read(bytes + offset, len - offset, &dlen);
		if (!dnr || dnr > len - offset || dlen > (uint64_t)(len - offset - dnr)) break;
		offset += dnr;

		if (parsed_fields < 64) {
			fields[parsed_fields].name = strdup(name_buf);
			fields[parsed_fields].type_tag = type_tag;
			fields[parsed_fields].len = (size_t)dlen;
			if (type_tag == CORM_HTOK_TYPE_TOKENS && g_htok_tok_decoder) {
				char *decoded = g_htok_tok_decoder(bytes + offset, (size_t)dlen);
				if (decoded) {
					fields[parsed_fields].data = (uint8_t *)decoded;
					fields[parsed_fields].len = strlen(decoded);
					fields[parsed_fields].type_tag = CORM_HTOK_TYPE_UTF8;
				} else {
					fields[parsed_fields].data = malloc((size_t)dlen + 1);
					if (fields[parsed_fields].data) {
						memcpy(fields[parsed_fields].data, bytes + offset, (size_t)dlen);
						fields[parsed_fields].data[dlen] = '\0';
					}
				}
			} else {
				fields[parsed_fields].data = malloc((size_t)dlen + 1);
				if (fields[parsed_fields].data) {
					memcpy(fields[parsed_fields].data, bytes + offset, (size_t)dlen);
					fields[parsed_fields].data[dlen] = '\0';
				}
			}
			parsed_fields++;
		}
		offset += (size_t)dlen;
	}

	/* Build Output JSON */
	stl_json_buf_t jb;
	stl_json_buf_init(&jb, STL_JSON_PLAIN);
	stl_json_buf_obj_begin(&jb);
	stl_json_buf_kv_str(&jb, "level", level);
	stl_json_buf_kv_str(&jb, "type", type);
	stl_json_buf_kv_str(&jb, "lifecycle", lifecycle);

	/* Timestamp */
	time_t tsec = (time_t)ts;
	struct tm *tm_val = gmtime(&tsec);
	if (tm_val) {
		char tbuf[32];
		strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%SZ", tm_val);
		stl_json_buf_kv_str(&jb, "timestamp", tbuf);
	}

	if (flags & CORM_HTOK_FLAG_HAS_SUPERSEDES)
		stl_json_buf_kv_int(&jb, "supersedes", (int64_t)supersedes);

	if (flags & CORM_HTOK_FLAG_HAS_SUPERSEDED_BY)
		stl_json_buf_kv_int(&jb, "supersededBy", (int64_t)supersededBy);

	if (evid_count > 0 && evidence) {
		stl_json_buf_key(&jb, "evidence");
		stl_json_buf_arr_begin(&jb);
		for (size_t i = 0; i < evid_count; i++)
			stl_json_buf_int(&jb, (int64_t)evidence[i]);
		stl_json_buf_arr_end(&jb);
	}

	field_entry_t *f_text = get_field(fields, parsed_fields, "text");
	if (f_text && f_text->data)
		stl_json_buf_kv_str(&jb, "summary", (const char *)f_text->data);

	field_entry_t *f_stand = get_field(fields, parsed_fields, "standing");
	if ((flags & CORM_HTOK_FLAG_IS_ANCHOR) || (f_stand && f_stand->data && f_stand->data[0] == '1'))
		stl_json_buf_kv_bool(&jb, "standing", true);

	field_entry_t *f_tags = get_field(fields, parsed_fields, "tags");
	if (f_tags && f_tags->data) {
		stl_json_buf_key(&jb, "tags");
		stl_json_buf_arr_begin(&jb);
		char *tcopy = strdup((const char *)f_tags->data);
		if (tcopy) {
			char *saveptr = NULL;
			char *tok = strtok_r(tcopy, "\n", &saveptr);
			while (tok) {
				if (*tok) stl_json_buf_str(&jb, tok);
				tok = strtok_r(NULL, "\n", &saveptr);
			}
			free(tcopy);
		}
		stl_json_buf_arr_end(&jb);
	}

	/* Context Object */
	field_entry_t *f_proj = get_field(fields, parsed_fields, "ctx_proj");
	field_entry_t *f_sub = get_field(fields, parsed_fields, "ctx_sub");
	field_entry_t *f_mod = get_field(fields, parsed_fields, "ctx_mod");
	field_entry_t *f_path = get_field(fields, parsed_fields, "ctx_path");
	field_entry_t *f_subj = get_field(fields, parsed_fields, "ctx_subj");
	field_entry_t *f_grid = get_field(fields, parsed_fields, "ctx_grid");

	if (f_proj || f_sub || f_mod || f_path || f_subj || f_grid) {
		stl_json_buf_key(&jb, "context");
		stl_json_buf_obj_begin(&jb);
		if (f_proj && f_proj->data)
			stl_json_buf_kv_str(&jb, "project", (const char *)f_proj->data);
		if (f_sub && f_sub->data)
			stl_json_buf_kv_str(&jb, "subsystem", (const char *)f_sub->data);
		if (f_mod && f_mod->data)
			stl_json_buf_kv_str(&jb, "module", (const char *)f_mod->data);
		if (f_path && f_path->data)
			stl_json_buf_kv_str(&jb, "path", (const char *)f_path->data);
		if (f_subj && f_subj->data)
			stl_json_buf_kv_str(&jb, "subject", (const char *)f_subj->data);
		if (f_grid && f_grid->data) {
			double gx = 0, gy = 0, gz = 0;
			int gn = sscanf((const char *)f_grid->data, "%lf,%lf,%lf", &gx, &gy, &gz);
			if (gn >= 2) {
				stl_json_buf_key(&jb, "grid");
				stl_json_buf_obj_begin(&jb);
				stl_json_buf_kv_double(&jb, "x", gx);
				stl_json_buf_kv_double(&jb, "y", gy);
				if (gn == 3) stl_json_buf_kv_double(&jb, "z", gz);
				stl_json_buf_obj_end(&jb);
			}
		}
		stl_json_buf_obj_end(&jb);
	}

	/* Episode Object */
	field_entry_t *f_prob = get_field(fields, parsed_fields, "ep_prob");
	field_entry_t *f_req = get_field(fields, parsed_fields, "ep_req");
	field_entry_t *f_out = get_field(fields, parsed_fields, "ep_out");
	field_entry_t *f_find = get_field(fields, parsed_fields, "ep_find");
	field_entry_t *f_diff = get_field(fields, parsed_fields, "ep_diff");
	field_entry_t *f_app = get_field(fields, parsed_fields, "ep_app");
	field_entry_t *f_sid = get_field(fields, parsed_fields, "ep_sid");
	field_entry_t *f_sfl = get_field(fields, parsed_fields, "ep_sfl");
	field_entry_t *f_lid = get_field(fields, parsed_fields, "ep_lid");
	field_entry_t *f_rid = get_field(fields, parsed_fields, "ep_rid");
	field_entry_t *f_tid = get_field(fields, parsed_fields, "ep_tid");

	if (f_prob || f_req || f_out || f_find || f_diff || f_app || f_sid || f_sfl || f_lid || f_rid || f_tid) {
		stl_json_buf_key(&jb, "episode");
		stl_json_buf_obj_begin(&jb);
		if (f_prob && f_prob->data)
			stl_json_buf_kv_str(&jb, "problem", (const char *)f_prob->data);
		if (f_req && f_req->data)
			stl_json_buf_kv_str(&jb, "request", (const char *)f_req->data);
		if (f_out && f_out->data)
			stl_json_buf_kv_str(&jb, "outcome", (const char *)f_out->data);
		if (f_find && f_find->data) {
			stl_json_buf_key(&jb, "findings");
			stl_json_buf_arr_begin(&jb);
			char *copy = strdup((const char *)f_find->data);
			if (copy) {
				char *sptr = NULL;
				char *line = strtok_r(copy, "\n", &sptr);
				while (line) {
					if (*line) stl_json_buf_str(&jb, line);
					line = strtok_r(NULL, "\n", &sptr);
				}
				free(copy);
			}
			stl_json_buf_arr_end(&jb);
		}
		if (f_diff && f_diff->data) {
			stl_json_buf_key(&jb, "diffs");
			stl_json_buf_arr_begin(&jb);
			char *copy = strdup((const char *)f_diff->data);
			if (copy) {
				char *sptr = NULL;
				char *line = strtok_r(copy, "\n", &sptr);
				while (line) {
					if (*line) stl_json_buf_str(&jb, line);
					line = strtok_r(NULL, "\n", &sptr);
				}
				free(copy);
			}
			stl_json_buf_arr_end(&jb);
		}
		if (f_app && f_app->data) {
			stl_json_buf_key(&jb, "approaches");
			stl_json_buf_arr_begin(&jb);
			char *copy = strdup((const char *)f_app->data);
			if (copy) {
				char *sptr = NULL;
				char *line = strtok_r(copy, "\n", &sptr);
				while (line) {
					char *tab1 = strchr(line, '\t');
					if (tab1) {
						*tab1 = '\0';
						char *outc = line;
						char *appr = tab1 + 1;
						char *reas = "";
						char *tab2 = strchr(appr, '\t');
						if (tab2) {
							*tab2 = '\0';
							reas = tab2 + 1;
						}
						stl_json_buf_obj_begin(&jb);
						stl_json_buf_kv_str(&jb, "outcome", outc);
						stl_json_buf_kv_str(&jb, "approach", appr);
						stl_json_buf_kv_str(&jb, "reason", reas);
						stl_json_buf_obj_end(&jb);
					}
					line = strtok_r(NULL, "\n", &sptr);
				}
				free(copy);
			}
			stl_json_buf_arr_end(&jb);
		}
		if (f_sid && f_sid->data) {
			if (f_sid->type_tag == CORM_HTOK_TYPE_UUID && f_sid->len == 16) {
				char ustr[37];
				htok_uuid_to_str(f_sid->data, ustr);
				stl_json_buf_kv_str(&jb, "sessionId", ustr);
			} else {
				stl_json_buf_kv_str(&jb, "sessionId", (const char *)f_sid->data);
			}
		}
		if (f_sfl && f_sfl->data)
			stl_json_buf_kv_str(&jb, "sessionFile", (const char *)f_sfl->data);
		if (f_lid && f_lid->data)
			stl_json_buf_kv_str(&jb, "leafId", (const char *)f_lid->data);
		if (f_rid && f_rid->data)
			stl_json_buf_kv_str(&jb, "runId", (const char *)f_rid->data);
		if (f_tid && f_tid->data)
			stl_json_buf_kv_str(&jb, "toolCallId", (const char *)f_tid->data);
		stl_json_buf_obj_end(&jb);
	}

	stl_json_buf_obj_end(&jb);

	/* Cleanup */
	for (size_t i = 0; i < parsed_fields; i++) {
		free(fields[i].name);
		free(fields[i].data);
	}
	free(evidence);

	if (jb.err) {
		stl_json_buf_free(&jb);
		return -11;
	}
	*out_json_len = jb.len;
	*out_json = stl_json_buf_take(&jb);
	return 0;
}
