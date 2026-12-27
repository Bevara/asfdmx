/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / ASF demultiplexer filter
 *
 *  Windows Media files: .asf, .wmv, .wma. Written from the public
 *  specification of the format (Microsoft, "Advanced Systems Format (ASF)
 *  Specification", revision 01.20).
 *
 *  A file is a header, that describes the streams, then packets of a constant
 *  size, each made of pieces of the media objects of the streams. The header is
 *  read once it is whole, and the packets as they come: the file is never held
 *  in memory.
 *
 *  One pid per stream whose codec a filter of the player decodes. The sound
 *  carries the WAVEFORMATEX of the file as decoder configuration. It is given
 *  as unframed: a multiplexer that takes any codec would otherwise write it as
 *  it is.
 *
 *  Not read: encrypted files (DRM), which are refused, and the indexes.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>

#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

/* streams are numbered from 1 to 127 */
#define MAX_STREAMS 128
/* larger than any header met, and than any picture */
#define MAX_HEADER 0x1000000
#define MAX_OBJECT 0x4000000
/* times are in milliseconds in the file */
#define TIMESCALE 1000

typedef struct
{
	GF_FilterPid *opid;
	Bool video, stopped;
	u64 frame_time; /* average, 100 ns, 0 if unknown */

	/* sound written in pieces that were shuffled ("audio spread"): rows of
	 * `span` packets of `packet` bytes, cut in chunks */
	u32 span, packet, chunk;

	/* the object being put together */
	u8 *obj;
	u32 obj_alloc, obj_size, obj_got, obj_num, obj_time;
	Bool obj_open, obj_key;
} Stream;

typedef struct
{
	GF_FilterPid *ipid;

	/* bytes not used yet */
	u8 *buf;
	u32 size, alloc;

	Bool header_done, failed;
	u32 packet_size;
	u64 preroll, nb_packets, packets_read;
	Stream *streams[MAX_STREAMS];
	u32 nb_open;
} GF_ASFDmxCtx;

static const u8 GUID_HEADER[16] = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
static const u8 GUID_DATA[16] = {0x36, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
static const u8 GUID_FILE[16] = {0xA1, 0xDC, 0xAB, 0x8C, 0x47, 0xA9, 0xCF, 0x11, 0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
static const u8 GUID_STREAM[16] = {0x91, 0x07, 0xDC, 0xB7, 0xB7, 0xA9, 0xCF, 0x11, 0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
static const u8 GUID_HEADER_EXT[16] = {0xB5, 0x03, 0xBF, 0x5F, 0x2E, 0xA9, 0xCF, 0x11, 0x8E, 0xE3, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
static const u8 GUID_STREAM_EXT[16] = {0xCB, 0xA5, 0xE6, 0x14, 0x72, 0xC6, 0x32, 0x43, 0x83, 0x99, 0xA9, 0x69, 0x52, 0x06, 0x5B, 0x5A};
static const u8 GUID_ENCRYPTION[16] = {0xFB, 0xB3, 0x11, 0x22, 0x23, 0xBD, 0xD2, 0x11, 0xB4, 0xB7, 0x00, 0xA0, 0xC9, 0x55, 0xFC, 0x6E};
static const u8 GUID_ENCRYPTION_EXT[16] = {0x14, 0xE6, 0x8A, 0x29, 0x22, 0x26, 0x17, 0x4C, 0xB9, 0x35, 0xDA, 0xE0, 0x7E, 0xE9, 0x28, 0x9C};
static const u8 GUID_AUDIO[16] = {0x40, 0x9E, 0x69, 0xF8, 0x4D, 0x5B, 0xCF, 0x11, 0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B};
static const u8 GUID_VIDEO[16] = {0xC0, 0xEF, 0x19, 0xBC, 0x4D, 0x5B, 0xCF, 0x11, 0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B};
static const u8 GUID_SPREAD[16] = {0x50, 0xCD, 0xC3, 0xBF, 0x8F, 0x61, 0xCF, 0x11, 0x8B, 0xB2, 0x00, 0xAA, 0x00, 0xB4, 0xE2, 0x20};

static u32 rd16(const u8 *p) { return p[0] | p[1] << 8; }
static u32 rd32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 rd64(const u8 *p) { return rd32(p) | (u64)rd32(p + 4) << 32; }

/* the lengths of the packet headers: absent, or on 1, 2 or 4 bytes */
static u32 len_size(u32 type) { return (type == 3) ? 4 : type; }
static u32 rd_len(const u8 *p, u32 type) { return (type == 1) ? p[0] : (type == 2) ? rd16(p) : (type == 3) ? rd32(p) : 0; }

static u32 video_codec(const u8 *tag)
{
	char t[5];
	u32 i;
	for (i = 0; i < 4; i++)
		t[i] = ((tag[i] >= 'a') && (tag[i] <= 'z')) ? (char)(tag[i] - 32) : (char)tag[i];
	t[4] = 0;
	if (!strcmp(t, "WVC1") || !strcmp(t, "WMVA")) return GF_CODECID_SMPTE_VC1;
	if (!strcmp(t, "WMV3")) return GF_4CC('W', 'M', 'V', '3');
	if (!strcmp(t, "WMV2")) return GF_4CC('W', 'M', 'V', '2');
	if (!strcmp(t, "WMV1")) return GF_4CC('W', 'M', 'V', '1');
	if (!strcmp(t, "MP43")) return GF_CODECID_MSPEG4_V3;
	if (!strcmp(t, "MP42")) return GF_4CC('M', 'P', '4', '2');
	return GF_CODECID_NONE;
}

static u32 audio_codec(u32 tag)
{
	switch (tag)
	{
	case 0x000A: return GF_4CC('W', 'M', 'A', 'V');
	case 0x0160: return GF_4CC('W', 'M', 'A', '1');
	case 0x0161: return GF_4CC('W', 'M', 'A', '2');
	case 0x0162: return GF_4CC('W', 'M', 'A', 'P');
	case 0x0163: return GF_4CC('W', 'M', 'A', 'L');
	default: return GF_CODECID_NONE;
	}
}

static void set_type(GF_FilterPid *pid, u32 type, u32 codec, u64 duration)
{
	gf_filter_pid_set_property(pid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(type));
	gf_filter_pid_set_property(pid, GF_PROP_PID_CODECID, &PROP_UINT(codec));
	gf_filter_pid_set_property(pid, GF_PROP_PID_TIMESCALE, &PROP_UINT(TIMESCALE));
	if (duration)
		gf_filter_pid_set_property(pid, GF_PROP_PID_DURATION, &PROP_FRAC64_INT((s64)duration, 10000000));
}

/* A Stream Properties object, without its first 24 bytes. */
static void read_stream(GF_Filter *filter, GF_ASFDmxCtx *ctx, const u8 *p, u64 len, u64 frame_time, u64 duration)
{
	Stream *st;
	const u8 *w = p + 54;
	u32 spec, corr, num, codec;
	Bool video;

	if (len < 54) return;
	spec = rd32(p + 40);
	corr = rd32(p + 44);
	num = rd16(p + 48) & 0x7F;
	if (!num || ctx->streams[num] || ((u64)spec + corr + 54 > len)) return;
	if (rd16(p + 48) & 0x8000)
	{
		GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[ASFDmx] Stream %u is encrypted, skipped\n", num));
		return;
	}

	video = !memcmp(p, GUID_VIDEO, 16) ? GF_TRUE : GF_FALSE;
	if (video)
	{
		/* size of the window, a byte, size of what follows, BITMAPINFOHEADER */
		if (spec < 11 + 40) return;
		codec = video_codec(w + 11 + 16);
	}
	else
	{
		if (memcmp(p, GUID_AUDIO, 16) || (spec < 18)) return;
		codec = audio_codec(rd16(w));
	}
	if (codec == GF_CODECID_NONE)
	{
		GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[ASFDmx] No filter decodes stream %u, skipped\n", num));
		return;
	}

	GF_SAFEALLOC(st, Stream);
	if (!st) return;
	st->opid = gf_filter_pid_new(filter);
	if (!st->opid)
	{
		gf_free(st);
		return;
	}
	st->video = video;
	ctx->streams[num] = st;
	ctx->nb_open++;
	gf_filter_pid_set_property(st->opid, GF_PROP_PID_ID, &PROP_UINT(num));
	if (video)
	{
		const u8 *bih = w + 11;
		u32 width = rd32(bih + 4), height = rd32(bih + 8), more = spec - 11 - 40;
		if (height & 0x80000000) height = 0 - height;
		st->frame_time = frame_time;
		set_type(st->opid, GF_STREAM_VISUAL, codec, duration);
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_WIDTH, &PROP_UINT(width));
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(height));
		if ((frame_time >= 10000) && (frame_time <= 100000000))
			gf_filter_pid_set_property(st->opid, GF_PROP_PID_FPS, &PROP_FRAC_INT(10000000, (u32)frame_time));
		if ((codec == GF_CODECID_SMPTE_VC1) && (more > 1))
		{
			/* as in MP4: 7 bytes that describe the stream, left empty but for the
			 * profile, then the headers. A byte before these is of no use. */
			u8 *cfg;
			const u8 *hdr = bih + 40;
			if (hdr[0] || (more > 3 && hdr[1] == 0 && hdr[2] == 0 && hdr[3] == 1))
			{
				hdr++;
				more--;
			}
			cfg = (u8 *)gf_malloc(7 + more);
			if (cfg)
			{
				memset(cfg, 0, 7);
				cfg[0] = 12 << 4;
				memcpy(cfg + 7, hdr, more);
				gf_filter_pid_set_property(st->opid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA_NO_COPY(cfg, 7 + more));
			}
		}
		else if (more)
			gf_filter_pid_set_property(st->opid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA((u8 *)bih + 40, more));
	}
	else
	{
		u32 extra = rd16(w + 16);
		if (extra > spec - 18) extra = spec - 18;
		set_type(st->opid, GF_STREAM_AUDIO, codec, duration);
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_UNFRAMED, &PROP_BOOL(GF_TRUE));
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_NUM_CHANNELS, &PROP_UINT(rd16(w + 2)));
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT(rd32(w + 4)));
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_BITRATE, &PROP_UINT(rd32(w + 8) * 8));
		gf_filter_pid_set_property(st->opid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA((u8 *)w, 18 + extra));
		if (!memcmp(p + 16, GUID_SPREAD, 16) && (corr >= 5))
		{
			const u8 *c = w + spec;
			st->span = c[0];
			st->packet = rd16(c + 1);
			st->chunk = rd16(c + 3);
			if ((st->span < 2) || !st->chunk || (st->packet % st->chunk) || (st->packet / st->chunk < 2))
				st->span = 0;
		}
	}
}

/* An Extended Stream Properties object: the average time of a picture, and at
 * its end, sometimes, the Stream Properties object itself. */
static const u8 *read_ext(const u8 *x, u64 len, u32 *num, u64 *frame_time, u64 *stream_len)
{
	u64 q = 88;
	u32 i, names, systems;
	*stream_len = 0;
	if (len < 88) return NULL;
	*num = rd16(x + 72) & 0x7F;
	*frame_time = rd64(x + 76);
	names = rd16(x + 84);
	systems = rd16(x + 86);
	for (i = 0; (i < names) && (q + 4 <= len); i++) q += 4 + (u64)rd16(x + q + 2);
	for (i = 0; (i < systems) && (q + 22 <= len); i++) q += 22 + (u64)rd32(x + q + 18);
	if ((q + 24 > len) || memcmp(x + q, GUID_STREAM, 16)) return NULL;
	*stream_len = rd64(x + q + 16);
	if ((*stream_len < 24) || (*stream_len > len - q)) return NULL;
	*stream_len -= 24;
	return x + q + 24;
}

static GF_Err read_header(GF_Filter *filter, GF_ASFDmxCtx *ctx, const u8 *h, u64 size)
{
	u64 o, times[MAX_STREAMS], duration = 0;
	u32 pass, num;

	memset(times, 0, sizeof(times));
	/* the times and durations first: objects come in any order */
	for (pass = 0; pass < 2; pass++)
	{
		for (o = 30; o + 24 <= size;)
		{
			const u8 *obj = h + o;
			u64 len = rd64(obj + 16);
			if ((len < 24) || (len > size - o)) break;
			if (!pass && (!memcmp(obj, GUID_ENCRYPTION, 16) || !memcmp(obj, GUID_ENCRYPTION_EXT, 16)))
			{
				GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[ASFDmx] This file is encrypted (DRM)\n"));
				return GF_NOT_SUPPORTED;
			}
			if (!memcmp(obj, GUID_FILE, 16) && (len >= 104))
			{
				ctx->nb_packets = rd64(obj + 56);
				duration = rd64(obj + 64);
				ctx->preroll = rd64(obj + 80);
				ctx->packet_size = rd32(obj + 92);
				/* a live recording says none */
				if (rd32(obj + 88) & 1) duration = ctx->nb_packets = 0;
				if (duration > ctx->preroll * 10000) duration -= ctx->preroll * 10000;
				else duration = 0;
			}
			else if (pass && !memcmp(obj, GUID_STREAM, 16))
			{
				num = (len >= 24 + 50) ? (rd16(obj + 24 + 48) & 0x7F) : 0;
				read_stream(filter, ctx, obj + 24, len - 24, times[num], duration);
			}
			else if (!memcmp(obj, GUID_HEADER_EXT, 16) && (len >= 46))
			{
				u64 e;
				for (e = 46; e + 24 <= len;)
				{
					const u8 *x = obj + e, *s;
					u64 xl = rd64(x + 16), sl, t;
					if ((xl < 24) || (xl > len - e)) break;
					if (!memcmp(x, GUID_STREAM_EXT, 16))
					{
						num = 0;
						t = 0;
						s = read_ext(x, xl, &num, &t, &sl);
						if (!pass) times[num] = t;
						else if (s) read_stream(filter, ctx, s, sl, t, duration);
					}
					e += xl;
				}
			}
			o += len;
		}
	}
	if ((ctx->packet_size < 16) || (ctx->packet_size > MAX_HEADER))
		return GF_NON_COMPLIANT_BITSTREAM;
	return ctx->nb_open ? GF_OK : GF_NOT_SUPPORTED;
}

/* Puts the chunks of a row back in order. */
static u8 *unspread(const Stream *st, u32 size)
{
	const u32 row = st->span * st->packet;
	u32 at = 0, i, x, y;
	u8 *out = (u8 *)gf_malloc(size);
	if (!out) return NULL;
	for (i = 0; i + row <= size; i += row)
		for (y = 0; y < st->span; y++)
			for (x = 0; x < st->packet / st->chunk; x++, at += st->chunk)
				memcpy(out + at, st->obj + i + (x * st->span + y) * st->chunk, st->chunk);
	memcpy(out + at, st->obj + at, size - at);
	return out;
}

static void send_object(GF_ASFDmxCtx *ctx, Stream *st)
{
	GF_FilterPacket *pck;
	u8 *data, *plain = NULL;
	u64 time = (st->obj_time > ctx->preroll) ? st->obj_time - ctx->preroll : 0;

	st->obj_open = GF_FALSE;
	if (!st->obj_size || st->stopped) return;
	if (st->span) plain = unspread(st, st->obj_size);
	pck = gf_filter_pck_new_alloc(st->opid, st->obj_size, &data);
	if (pck)
	{
		memcpy(data, plain ? plain : st->obj, st->obj_size);
		gf_filter_pck_set_cts(pck, time);
		if (st->video) gf_filter_pck_set_dts(pck, time);
		gf_filter_pck_set_sap(pck, (!st->video || st->obj_key) ? GF_FILTER_SAP_1 : GF_FILTER_SAP_NONE);
		gf_filter_pck_set_framing(pck, GF_TRUE, GF_TRUE);
		gf_filter_pck_send(pck);
	}
	gf_free(plain);
}

/* A piece of an object, `at` bytes from its start. */
static void add_piece(GF_ASFDmxCtx *ctx, Stream *st, const u8 *data, u32 len, u32 num, u32 at, u32 total, u32 time, Bool key)
{
	if (!at)
	{
		if (!total || (total > MAX_OBJECT)) return;
		if (total > st->obj_alloc)
		{
			u8 *more = (u8 *)gf_realloc(st->obj, total);
			if (!more) return;
			st->obj = more;
			st->obj_alloc = total;
		}
		st->obj_open = GF_TRUE;
		st->obj_num = num;
		st->obj_size = total;
		st->obj_got = 0;
		st->obj_time = time;
		st->obj_key = key;
	}
	else if (!st->obj_open || (num != st->obj_num) || (at != st->obj_got))
	{
		/* a piece was lost: the object is */
		st->obj_open = GF_FALSE;
		return;
	}
	if (len > st->obj_size - st->obj_got) len = st->obj_size - st->obj_got;
	memcpy(st->obj + st->obj_got, data, len);
	st->obj_got += len;
	if (st->obj_got == st->obj_size)
		send_object(ctx, st);
}

static void read_packet(GF_ASFDmxCtx *ctx, const u8 *p)
{
	const u8 *end = p + ctx->packet_size, *q = p;
	u32 flags, props, need, plen, pad, count = 1, len_type = 0, i;
	Bool multiple;

	/* error correction data */
	if (*q & 0x80) q += 1 + (*q & 0x0F);
	if (q + 2 > end) return;
	flags = *q++;
	props = *q++;
	need = len_size((flags >> 5) & 3) + len_size((flags >> 1) & 3) + len_size((flags >> 3) & 3) + 6;
	if ((u32)(end - q) < need) return;
	plen = rd_len(q, (flags >> 5) & 3);
	q += len_size((flags >> 5) & 3) + len_size((flags >> 1) & 3);
	pad = rd_len(q, (flags >> 3) & 3);
	/* then the time it was sent at and its duration */
	q += len_size((flags >> 3) & 3) + 6;
	if (((flags >> 5) & 3) && (plen < ctx->packet_size)) end = p + plen;
	if (q >= end) return;
	multiple = flags & 1;
	if (multiple)
	{
		count = *q & 0x3F;
		len_type = *q++ >> 6;
	}
	else if (pad < (u32)(end - q)) end -= pad;

	for (i = 0; i < count; i++)
	{
		const u32 rt = props & 3, ot = (props >> 2) & 3, nt = (props >> 4) & 3;
		u32 num, obj, off, rep, len;
		const u8 *r;
		Stream *st;
		Bool key;

		if (q >= end || (u32)(end - q) < 1 + len_size(nt) + len_size(ot) + len_size(rt)) return;
		num = *q & 0x7F;
		key = (*q++ & 0x80) ? GF_TRUE : GF_FALSE;
		obj = rd_len(q, nt); q += len_size(nt);
		off = rd_len(q, ot); q += len_size(ot);
		rep = rd_len(q, rt); q += len_size(rt);
		if (rep > (u32)(end - q)) return;
		r = q;
		q += rep;
		if (multiple)
		{
			if ((u32)(end - q) < len_size(len_type)) return;
			len = rd_len(q, len_type);
			q += len_size(len_type);
			if (len > (u32)(end - q)) return;
		}
		else len = (u32)(end - q);
		st = ctx->streams[num];
		if (st && (rep >= 8))
			add_piece(ctx, st, q, len, obj, off, rd32(r), rd32(r + 4), key);
		else if (st && (rep == 1) && len)
		{
			/* whole objects, each after its size on a byte. What is elsewhere the
			 * offset is the time of the first; a byte says that between them. */
			const u8 *s = q + 1, *se = q + len;
			u32 n, time = off;
			while (s < se)
			{
				n = *s++;
				if (n > (u32)(se - s)) break;
				add_piece(ctx, st, s, n, obj++, 0, n, time, key);
				time += q[0];
				s += n;
			}
		}
		q += len;
	}
}

static void close_streams(GF_ASFDmxCtx *ctx, Bool remove)
{
	u32 i;
	for (i = 0; i < MAX_STREAMS; i++)
	{
		Stream *st = ctx->streams[i];
		if (!st) continue;
		if (remove) gf_filter_pid_remove(st->opid);
		gf_free(st->obj);
		gf_free(st);
		ctx->streams[i] = NULL;
	}
	ctx->nb_open = 0;
}

static GF_Err asfdmx_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_ASFDmxCtx *ctx = (GF_ASFDmxCtx *)gf_filter_get_udta(filter);
	if (is_remove)
	{
		ctx->ipid = NULL;
		close_streams(ctx, GF_TRUE);
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid)) return GF_NOT_SUPPORTED;
	ctx->ipid = pid;
	return GF_OK;
}

/* The file is read once, from its start, for all the streams. The end of one,
 * that no filter decodes for instance, must not stop the others. */
static Bool asfdmx_process_event(GF_Filter *filter, const GF_FilterEvent *evt)
{
	GF_ASFDmxCtx *ctx = (GF_ASFDmxCtx *)gf_filter_get_udta(filter);
	u32 i;
	if ((evt->base.type != GF_FEVT_PLAY) && (evt->base.type != GF_FEVT_STOP)) return GF_FALSE;
	for (i = 0; i < MAX_STREAMS; i++)
		if (ctx->streams[i] && (ctx->streams[i]->opid == evt->base.on_pid))
			ctx->streams[i]->stopped = (evt->base.type == GF_FEVT_STOP) ? GF_TRUE : GF_FALSE;
	if (evt->base.type == GF_FEVT_PLAY) return GF_TRUE;
	for (i = 0; i < MAX_STREAMS; i++)
		if (ctx->streams[i] && !ctx->streams[i]->stopped) return GF_TRUE;
	return GF_FALSE;
}

static GF_Err asfdmx_process(GF_Filter *filter)
{
	GF_ASFDmxCtx *ctx = (GF_ASFDmxCtx *)gf_filter_get_udta(filter);
	GF_FilterPacket *pck;
	const u8 *data;
	u32 size, at = 0, i;

	if (!ctx->ipid) return GF_OK;
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (!gf_filter_pid_is_eos(ctx->ipid)) return GF_OK;
		if (!ctx->header_done && !ctx->failed)
		{
			ctx->failed = GF_TRUE;
			gf_filter_setup_failure(filter, GF_NON_COMPLIANT_BITSTREAM);
		}
		for (i = 0; i < MAX_STREAMS; i++)
			if (ctx->streams[i]) gf_filter_pid_set_eos(ctx->streams[i]->opid);
		return GF_EOS;
	}
	data = gf_filter_pck_get_data(pck, &size);
	if (ctx->failed || !data || !size)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}
	if (size > 0xFFFFFFFF - ctx->size) return GF_OUT_OF_MEM;
	if (ctx->size + size > ctx->alloc)
	{
		u8 *more = (u8 *)gf_realloc(ctx->buf, ctx->size + size);
		if (!more) return GF_OUT_OF_MEM;
		ctx->buf = more;
		ctx->alloc = ctx->size + size;
	}
	memcpy(ctx->buf + ctx->size, data, size);
	ctx->size += size;
	gf_filter_pid_drop_packet(ctx->ipid);

	if (!ctx->header_done)
	{
		u64 hsize;
		GF_Err e = GF_OK;
		if (ctx->size < 30) return GF_OK;
		hsize = rd64(ctx->buf + 16);
		if (memcmp(ctx->buf, GUID_HEADER, 16) || (hsize < 30) || (hsize > MAX_HEADER)) e = GF_NON_COMPLIANT_BITSTREAM;
		/* the packets start after the 50 bytes of the Data object */
		else if (ctx->size < hsize + 50) return GF_OK;
		else if (memcmp(ctx->buf + hsize, GUID_DATA, 16)) e = GF_NON_COMPLIANT_BITSTREAM;
		else e = read_header(filter, ctx, ctx->buf, hsize);
		if (e)
		{
			ctx->failed = GF_TRUE;
			ctx->size = 0;
			gf_filter_setup_failure(filter, e);
			return e;
		}
		ctx->header_done = GF_TRUE;
		at = (u32)hsize + 50;
	}
	/* what follows the packets, an index, is not read */
	while ((ctx->size - at >= ctx->packet_size) && (!ctx->nb_packets || (ctx->packets_read < ctx->nb_packets)))
	{
		read_packet(ctx, ctx->buf + at);
		ctx->packets_read++;
		at += ctx->packet_size;
	}
	if (ctx->nb_packets && (ctx->packets_read >= ctx->nb_packets)) at = ctx->size;
	ctx->size -= at;
	memmove(ctx->buf, ctx->buf + at, ctx->size);
	return GF_OK;
}

static void asfdmx_finalize(GF_Filter *filter)
{
	GF_ASFDmxCtx *ctx = (GF_ASFDmxCtx *)gf_filter_get_udta(filter);
	close_streams(ctx, GF_FALSE);
	gf_free(ctx->buf);
}

static const char *asfdmx_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	if ((size < 16) || memcmp(data, GUID_HEADER, 16)) return NULL;
	*score = GF_FPROBE_SUPPORTED;
	return "video/x-ms-asf";
}

static const GF_FilterCapability ASFDmxCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "asf|wmv|wma|wm"),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "video/x-ms-asf|video/x-ms-wmv|audio/x-ms-wma|video/x-ms-wm|application/vnd.ms-asf"),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_SMPTE_VC1),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'V', '3')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'V', '2')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'V', '1')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_MSPEG4_V3),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('M', 'P', '4', '2')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', '1')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', '2')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', 'P')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', 'L')),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', 'V')),
};

GF_FilterRegister ASFDmxRegister = {
	.name = "asfdmx",
	GF_FS_SET_DESCRIPTION("ASF demultiplexer")
	GF_FS_SET_HELP("This filter demultiplexes ASF, the container of Windows Media files (.wmv, .wma, .asf): VC-1, WMV 7 to 9 and MPEG-4 version 2 and 3 of Microsoft, Windows Media Audio, for the filters that decode them.")
	.private_size = sizeof(GF_ASFDmxCtx),
	SETCAPS(ASFDmxCaps),
	.configure_pid = asfdmx_configure_pid,
	.probe_data = asfdmx_probe_data,
	.process = asfdmx_process,
	.process_event = asfdmx_process_event,
	.finalize = asfdmx_finalize,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE asfdmx_register(GF_FilterSession *session)
{
	return &ASFDmxRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_asfdmx(void) {
	gf_filter_auto_register("asfdmx", asfdmx_register);
}
