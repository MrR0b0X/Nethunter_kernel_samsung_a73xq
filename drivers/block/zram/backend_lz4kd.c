// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/lz4kd.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/vmalloc.h>
#include "backend_lz4kd.h"

static int lz4kd_setup_params(struct zcomp_params *params)
{
	return params->dict_sz ? -EOPNOTSUPP : 0;
}

static void lz4kd_release_params(struct zcomp_params *params)
{
}

static int lz4kd_create(struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	ctx->context = vmalloc(lz4kd_encode_state_bytes_min());
	return ctx->context ? 0 : -ENOMEM;
}

static void lz4kd_destroy(struct zcomp_ctx *ctx)
{
	vfree(ctx->context);
}

static int lz4kd_compress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			 struct zcomp_req *req)
{
	int len = lz4kd_encode(ctx->context, req->src, req->dst,
			      req->src_len, req->dst_len, 0);

	if (len < 0)
		return -EINVAL;
	if (!len) {
		/* Zram stores page-sized results without compression. */
		if (req->dst_len < req->src_len)
			return -EINVAL;
		memcpy(req->dst, req->src, req->src_len);
		len = req->src_len;
	}
	req->dst_len = len;
	return 0;
}

static int lz4kd_decompress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			   struct zcomp_req *req)
{
	int len = lz4kd_decode(req->src, req->dst, req->src_len, req->dst_len);

	return len == req->dst_len ? 0 : -EINVAL;
}

const struct zcomp_ops backend_lz4kd = {
	.compress = lz4kd_compress,
	.decompress = lz4kd_decompress,
	.create_ctx = lz4kd_create,
	.destroy_ctx = lz4kd_destroy,
	.setup_params = lz4kd_setup_params,
	.release_params = lz4kd_release_params,
	.name = "lz4kd",
};
