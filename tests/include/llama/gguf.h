/*
 * GGUF model-file parser for freestanding Mach test modules.
 *
 * Copyright (C) 2026 llama.limbo authors
 *
 * Ported to C from llama.limbo (lib/gguf.b, module/gguf.m),
 * https://github.com/cogpy/llama.limbo.  That project is licensed
 * under the GNU Affero General Public License version 3; this file is
 * a derivative work and is distributed under the same license.  The
 * license text is in LICENSE.AGPL-3.0 beside this file.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * Format reference: https://github.com/ggml-org/ggml/blob/master/docs/gguf.md
 *
 * Differences from the Limbo source (see docs/llama-inference.md):
 *   - The file is parsed from a memory image, not a file descriptor.
 *     Strings, arrays and tensor data are returned as pointers into
 *     the image; nothing is copied or allocated.
 *   - Every read is bounds-checked and a malformed file is an error.
 *   - general.alignment is honoured when locating the data section.
 *   - Version 1 is rejected.  The Limbo source reads its 32-bit string
 *     lengths as 64-bit, so it cannot parse a version 1 file either.
 */

#ifndef _LLAMA_GGUF_H_
#define _LLAMA_GGUF_H_

#include <stddef.h>
#include <stdint.h>

#include <llama/lmath.h>
#include <llama/tensor.h>

/* Metadata value types. */
#define GGUF_UINT8	0
#define GGUF_INT8	1
#define GGUF_UINT16	2
#define GGUF_INT16	3
#define GGUF_UINT32	4
#define GGUF_INT32	5
#define GGUF_FLOAT32	6
#define GGUF_BOOL	7
#define GGUF_STRING	8
#define GGUF_ARRAY	9
#define GGUF_UINT64	10
#define GGUF_INT64	11
#define GGUF_FLOAT64	12

#define GGUF_DEFAULT_ALIGNMENT	32
#define GGUF_MAX_DIMS		4

/* Error codes returned by gguf_open and gguf_peek_counts. */
#define GGUF_OK			0
#define GGUF_E_SHORT		(-1)	/* image ends inside a field */
#define GGUF_E_MAGIC		(-2)	/* not a GGUF file */
#define GGUF_E_VERSION		(-3)	/* version other than 2 or 3 */
#define GGUF_E_CAPACITY		(-4)	/* more entries than the caller's arrays hold */
#define GGUF_E_FORMAT		(-5)	/* a field has an impossible value */

/* A string inside the image.  Not NUL-terminated. */
struct gguf_str {
	const char *p;
	uint32_t n;
};

/* One metadata key/value pair. */
struct gguf_kv {
	struct gguf_str key;
	uint32_t vtype;
	int64_t ival;		/* integer and BOOL types */
	double fval;		/* FLOAT32, FLOAT64 */
	struct gguf_str sval;	/* STRING */
	uint32_t atype;		/* ARRAY: element type */
	uint64_t acount;	/* ARRAY: element count */
	const uint8_t *adata;	/* ARRAY: first element */
};

/* One tensor descriptor. */
struct gguf_tensor {
	struct gguf_str name;
	uint32_t ndim;
	uint64_t ne[GGUF_MAX_DIMS];	/* elements per dimension */
	uint32_t dtype;			/* ggml_type, as in tensor.h */
	uint64_t offset;		/* from the start of the data section */
	uint64_t nbytes;		/* 0 when dtype is not supported */
};

struct gguf_model {
	const uint8_t *image;
	size_t size;
	uint32_t version;
	uint32_t alignment;
	size_t data_offset;
	struct gguf_kv *kvs;
	uint32_t n_kv;
	struct gguf_tensor *tensors;
	uint32_t n_tensors;
};

/*
 * Bounds-checked little-endian reader.  After any failed read, err is
 * set and every later read returns zero, so callers may check once.
 */
struct gguf_rd {
	const uint8_t *p;
	size_t size;
	size_t pos;
	int err;
};

static inline int gguf_rd_need(struct gguf_rd *r, uint64_t n)
{
	if (r->err)
		return 0;
	if (n > (uint64_t) (r->size - r->pos)) {
		r->err = GGUF_E_SHORT;
		return 0;
	}
	return 1;
}

static inline uint32_t gguf_rd_u8(struct gguf_rd *r)
{
	if (!gguf_rd_need(r, 1))
		return 0;
	return r->p[r->pos++];
}

static inline uint32_t gguf_rd_u16(struct gguf_rd *r)
{
	uint32_t v;

	if (!gguf_rd_need(r, 2))
		return 0;
	v = lt_getle16(r->p + r->pos);
	r->pos += 2;
	return v;
}

static inline uint32_t gguf_rd_u32(struct gguf_rd *r)
{
	uint32_t v;

	if (!gguf_rd_need(r, 4))
		return 0;
	v = lt_getle32(r->p + r->pos);
	r->pos += 4;
	return v;
}

static inline uint64_t gguf_getle64(const uint8_t *b)
{
	return (uint64_t) lt_getle32(b) | ((uint64_t) lt_getle32(b + 4) << 32);
}

static inline uint64_t gguf_rd_u64(struct gguf_rd *r)
{
	uint64_t v;

	if (!gguf_rd_need(r, 8))
		return 0;
	v = gguf_getle64(r->p + r->pos);
	r->pos += 8;
	return v;
}

/* Length-prefixed string: uint64 length, then that many bytes. */
static inline struct gguf_str gguf_rd_str(struct gguf_rd *r)
{
	struct gguf_str s = { NULL, 0 };
	uint64_t n = gguf_rd_u64(r);

	if (r->err)
		return s;
	if (n > 0xffffffffULL) {
		r->err = GGUF_E_FORMAT;
		return s;
	}
	if (!gguf_rd_need(r, n))
		return s;
	s.p = (const char *) (r->p + r->pos);
	s.n = (uint32_t) n;
	r->pos += (size_t) n;
	return s;
}

/* Bytes per element of a fixed-size value type; 0 for STRING, ARRAY
   and unknown types. */
static inline uint32_t gguf_scalar_bytes(uint32_t vtype)
{
	switch (vtype) {
	case GGUF_UINT8:
	case GGUF_INT8:
	case GGUF_BOOL:
		return 1;
	case GGUF_UINT16:
	case GGUF_INT16:
		return 2;
	case GGUF_UINT32:
	case GGUF_INT32:
	case GGUF_FLOAT32:
		return 4;
	case GGUF_UINT64:
	case GGUF_INT64:
	case GGUF_FLOAT64:
		return 8;
	default:
		return 0;
	}
}

static inline int gguf_is_int_type(uint32_t vtype)
{
	uint32_t sz = gguf_scalar_bytes(vtype);

	return sz != 0 && vtype != GGUF_FLOAT32 && vtype != GGUF_FLOAT64;
}

/* Decode a fixed-size integer or BOOL value at b. */
static inline int64_t gguf_get_scalar_int(uint32_t vtype, const uint8_t *b)
{
	switch (vtype) {
	case GGUF_UINT8:
	case GGUF_BOOL:
		return b[0];
	case GGUF_INT8:
		return (int8_t) b[0];
	case GGUF_UINT16:
		return lt_getle16(b);
	case GGUF_INT16:
		return (int16_t) lt_getle16(b);
	case GGUF_UINT32:
		return lt_getle32(b);
	case GGUF_INT32:
		return (int32_t) lt_getle32(b);
	case GGUF_UINT64:
	case GGUF_INT64:
		return (int64_t) gguf_getle64(b);
	default:
		return 0;
	}
}

/* Decode a FLOAT32 or FLOAT64 value at b. */
static inline double gguf_get_scalar_float(uint32_t vtype, const uint8_t *b)
{
	if (vtype == GGUF_FLOAT32)
		return lt_f32_to_real(lt_getle32(b));
	if (vtype == GGUF_FLOAT64)
		return lm_from_bits(gguf_getle64(b));
	return 0.0;
}

/* Parse one key/value pair at the reader's position. */
static inline void gguf_rd_kv(struct gguf_rd *r, struct gguf_kv *kv)
{
	uint32_t sz;
	uint64_t i;

	kv->ival = 0;
	kv->fval = 0.0;
	kv->sval.p = NULL;
	kv->sval.n = 0;
	kv->atype = 0;
	kv->acount = 0;
	kv->adata = NULL;

	kv->key = gguf_rd_str(r);
	kv->vtype = gguf_rd_u32(r);
	if (r->err)
		return;

	sz = gguf_scalar_bytes(kv->vtype);
	if (sz != 0) {
		if (!gguf_rd_need(r, sz))
			return;
		if (gguf_is_int_type(kv->vtype))
			kv->ival = gguf_get_scalar_int(kv->vtype, r->p + r->pos);
		else
			kv->fval = gguf_get_scalar_float(kv->vtype, r->p + r->pos);
		r->pos += sz;
		return;
	}

	if (kv->vtype == GGUF_STRING) {
		kv->sval = gguf_rd_str(r);
		return;
	}

	if (kv->vtype != GGUF_ARRAY) {
		r->err = GGUF_E_FORMAT;
		return;
	}

	kv->atype = gguf_rd_u32(r);
	kv->acount = gguf_rd_u64(r);
	if (r->err)
		return;
	kv->adata = r->p + r->pos;

	sz = gguf_scalar_bytes(kv->atype);
	if (sz != 0) {
		if (kv->acount > (uint64_t) (r->size - r->pos) / sz) {
			r->err = GGUF_E_SHORT;
			return;
		}
		r->pos += (size_t) (kv->acount * sz);
		return;
	}

	if (kv->atype != GGUF_STRING) {
		/* nested arrays and unknown element types */
		r->err = GGUF_E_FORMAT;
		return;
	}
	/* Every string occupies at least its 8-byte length, which bounds
	   the loop by the bytes actually present. */
	if (kv->acount > (uint64_t) (r->size - r->pos) / 8) {
		r->err = GGUF_E_SHORT;
		return;
	}
	for (i = 0; i < kv->acount && !r->err; i++)
		(void) gguf_rd_str(r);
}

/* Parse one tensor descriptor at the reader's position. */
static inline void gguf_rd_tensor(struct gguf_rd *r, struct gguf_tensor *t)
{
	uint64_t n = 1;
	uint32_t d;

	t->name = gguf_rd_str(r);
	t->ndim = gguf_rd_u32(r);
	if (r->err)
		return;
	if (t->ndim > GGUF_MAX_DIMS) {
		r->err = GGUF_E_FORMAT;
		return;
	}
	for (d = 0; d < GGUF_MAX_DIMS; d++)
		t->ne[d] = 1;
	for (d = 0; d < t->ndim; d++) {
		t->ne[d] = gguf_rd_u64(r);
		if (r->err)
			return;
		if (t->ne[d] != 0 && n > 0xffffffffffffffffULL / t->ne[d]) {
			r->err = GGUF_E_FORMAT;
			return;
		}
		n *= t->ne[d];
	}
	t->dtype = gguf_rd_u32(r);
	t->offset = gguf_rd_u64(r);
	/* Bound n so that the byte count cannot overflow either. */
	if (n > 0xffffffffffffffffULL / 8) {
		r->err = GGUF_E_FORMAT;
		return;
	}
	t->nbytes = lt_data_bytes(t->dtype, n);
}

/* Read the fixed header and check the entry counts against the image
   size.  On success the reader is positioned at the first key/value. */
static inline int gguf_rd_header(struct gguf_rd *r, const void *image,
				 size_t size, uint32_t *version,
				 uint64_t *n_tensors, uint64_t *n_kv)
{
	r->p = (const uint8_t *) image;
	r->size = size;
	r->pos = 0;
	r->err = 0;

	if (size < 4)
		return GGUF_E_SHORT;
	if (r->p[0] != 'G' || r->p[1] != 'G' || r->p[2] != 'U' || r->p[3] != 'F')
		return GGUF_E_MAGIC;
	r->pos = 4;

	*version = gguf_rd_u32(r);
	if (r->err)
		return r->err;
	if (*version != 2 && *version != 3)
		return GGUF_E_VERSION;

	*n_tensors = gguf_rd_u64(r);
	*n_kv = gguf_rd_u64(r);
	if (r->err)
		return r->err;

	/* A key/value needs at least 13 bytes (key length, type, one
	   byte of value) and a tensor descriptor at least 24 (name
	   length, ndim, dtype, offset). */
	if (*n_kv > (uint64_t) (size - r->pos) / 13
	    || *n_tensors > (uint64_t) (size - r->pos) / 24)
		return GGUF_E_SHORT;
	return GGUF_OK;
}

/*
 * Report how many key/value pairs and tensors the image declares, so
 * the caller can size the arrays passed to gguf_open.  The counts are
 * bounded by the image size.
 */
static inline int gguf_peek_counts(const void *image, size_t size,
				   uint32_t *n_kv, uint32_t *n_tensors)
{
	struct gguf_rd r;
	uint32_t version;
	uint64_t nt, nk;
	int err;

	err = gguf_rd_header(&r, image, size, &version, &nt, &nk);
	if (err)
		return err;
	*n_kv = (uint32_t) nk;
	*n_tensors = (uint32_t) nt;
	return GGUF_OK;
}

static inline int gguf_str_eq(struct gguf_str s, const char *z)
{
	uint32_t i;

	for (i = 0; i < s.n; i++)
		if (z[i] == '\0' || z[i] != s.p[i])
			return 0;
	return z[s.n] == '\0';
}

static inline const struct gguf_kv *gguf_find_kv(const struct gguf_model *m,
						 const char *key)
{
	uint32_t i;

	for (i = 0; i < m->n_kv; i++)
		if (gguf_str_eq(m->kvs[i].key, key))
			return &m->kvs[i];
	return NULL;
}

/* Integer value of key, or def when the key is absent or is not an
   integer or BOOL. */
static inline int64_t gguf_get_int(const struct gguf_model *m, const char *key,
				   int64_t def)
{
	const struct gguf_kv *kv = gguf_find_kv(m, key);

	if (kv == NULL || !gguf_is_int_type(kv->vtype))
		return def;
	return kv->ival;
}

/* Float value of key, or def when the key is absent or is not a
   FLOAT32 or FLOAT64. */
static inline double gguf_get_float(const struct gguf_model *m, const char *key,
				    double def)
{
	const struct gguf_kv *kv = gguf_find_kv(m, key);

	if (kv == NULL
	    || (kv->vtype != GGUF_FLOAT32 && kv->vtype != GGUF_FLOAT64))
		return def;
	return kv->fval;
}

/* String value of key, or an empty string when the key is absent or is
   not a STRING. */
static inline struct gguf_str gguf_get_str(const struct gguf_model *m,
					   const char *key)
{
	const struct gguf_kv *kv = gguf_find_kv(m, key);
	struct gguf_str none = { NULL, 0 };

	if (kv == NULL || kv->vtype != GGUF_STRING)
		return none;
	return kv->sval;
}

static inline const struct gguf_tensor *
gguf_find_tensor(const struct gguf_model *m, const char *name)
{
	uint32_t i;

	for (i = 0; i < m->n_tensors; i++)
		if (gguf_str_eq(m->tensors[i].name, name))
			return &m->tensors[i];
	return NULL;
}

/* Pointer to a tensor's data, or NULL when its type is unsupported or
   its bytes do not lie inside the image. */
static inline const uint8_t *gguf_tensor_data(const struct gguf_model *m,
					      const struct gguf_tensor *t)
{
	uint64_t avail = (uint64_t) (m->size - m->data_offset);

	if (t->nbytes == 0 || t->offset > avail || t->nbytes > avail - t->offset)
		return NULL;
	return m->image + m->data_offset + (size_t) t->offset;
}

/* Element i of an integer or BOOL array.  Returns 0, or -1 when kv is
   not such an array or i is out of range. */
static inline int gguf_arr_int(const struct gguf_kv *kv, uint64_t i,
			       int64_t *out)
{
	if (kv->vtype != GGUF_ARRAY || !gguf_is_int_type(kv->atype)
	    || i >= kv->acount)
		return -1;
	*out = gguf_get_scalar_int(kv->atype, kv->adata
				   + (size_t) i * gguf_scalar_bytes(kv->atype));
	return 0;
}

/* Element i of a FLOAT32 or FLOAT64 array.  Returns 0 or -1 as above. */
static inline int gguf_arr_float(const struct gguf_kv *kv, uint64_t i,
				 double *out)
{
	if (kv->vtype != GGUF_ARRAY
	    || (kv->atype != GGUF_FLOAT32 && kv->atype != GGUF_FLOAT64)
	    || i >= kv->acount)
		return -1;
	*out = gguf_get_scalar_float(kv->atype, kv->adata
				     + (size_t) i * gguf_scalar_bytes(kv->atype));
	return 0;
}

/*
 * Iterator over a STRING array.  Elements are variable-length, so they
 * are visited in order.  gguf_open has already checked that every
 * element lies inside the image.
 */
struct gguf_str_iter {
	const uint8_t *p;
	uint64_t left;
};

/* Returns 0, or -1 when kv is not a STRING array. */
static inline int gguf_str_iter_init(const struct gguf_kv *kv,
				     struct gguf_str_iter *it)
{
	if (kv->vtype != GGUF_ARRAY || kv->atype != GGUF_STRING) {
		it->p = NULL;
		it->left = 0;
		return -1;
	}
	it->p = kv->adata;
	it->left = kv->acount;
	return 0;
}

/* Fetch the next element.  Returns 1, or 0 at the end of the array. */
static inline int gguf_str_iter_next(struct gguf_str_iter *it,
				     struct gguf_str *s)
{
	uint64_t n;

	if (it->left == 0)
		return 0;
	n = gguf_getle64(it->p);
	s->p = (const char *) (it->p + 8);
	s->n = (uint32_t) n;
	it->p += 8 + (size_t) n;
	it->left--;
	return 1;
}

/*
 * Parse a GGUF image.
 *
 * kvs and tensors are caller-provided arrays that receive the parsed
 * entries; gguf_peek_counts reports how large they must be.  The image
 * must stay mapped for as long as the model is used.
 *
 * Returns GGUF_OK or one of the GGUF_E_* codes.
 */
static inline int gguf_open(struct gguf_model *m, const void *image,
			    size_t size, struct gguf_kv *kvs, uint32_t max_kv,
			    struct gguf_tensor *tensors, uint32_t max_tensors)
{
	struct gguf_rd r;
	const struct gguf_kv *akv;
	uint64_t n_tensors, n_kv, off;
	uint32_t i, align;
	int err;

	err = gguf_rd_header(&r, image, size, &m->version, &n_tensors, &n_kv);
	if (err)
		return err;
	if (n_kv > max_kv || n_tensors > max_tensors)
		return GGUF_E_CAPACITY;

	m->image = (const uint8_t *) image;
	m->size = size;
	m->kvs = kvs;
	m->n_kv = (uint32_t) n_kv;
	m->tensors = tensors;
	m->n_tensors = (uint32_t) n_tensors;

	for (i = 0; i < m->n_kv; i++) {
		gguf_rd_kv(&r, &kvs[i]);
		if (r.err)
			return r.err;
	}
	for (i = 0; i < m->n_tensors; i++) {
		gguf_rd_tensor(&r, &tensors[i]);
		if (r.err)
			return r.err;
	}

	/* The data section starts at the next multiple of the alignment,
	   which must be a non-zero power of two. */
	align = GGUF_DEFAULT_ALIGNMENT;
	akv = gguf_find_kv(m, "general.alignment");
	if (akv != NULL) {
		if (akv->vtype != GGUF_UINT32)
			return GGUF_E_FORMAT;
		align = (uint32_t) akv->ival;
		if (align == 0 || (align & (align - 1)) != 0)
			return GGUF_E_FORMAT;
	}
	m->alignment = align;

	off = ((uint64_t) r.pos + align - 1) & ~((uint64_t) align - 1);
	if (off > size)
		off = size;	/* no data section; every tensor lookup fails */
	m->data_offset = (size_t) off;
	return GGUF_OK;
}

#endif /* _LLAMA_GGUF_H_ */
