// SPDX-License-Identifier: GPL-2.0-or-later

#define pr_fmt(fmt) "zstd: " fmt

#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/zstd.h>

#include "backend_zstd.h"

/* Default zstd compression level, matching ZSTD_DEFAULT_CLEVEL. */
#define ZSTD_BACKEND_DEFAULT_CLEVEL	3

struct zstd_ctx {
	ZSTD_CCtx *cctx;
	ZSTD_DCtx *dctx;
	void *cctx_mem;
	void *dctx_mem;
};

struct zstd_params {
	ZSTD_CDict *cdict;
	ZSTD_DDict *ddict;
	void *cdict_mem;
	void *ddict_mem;
	ZSTD_parameters params;
};

static void zstd_release_params(struct zcomp_params *params)
{
	struct zstd_params *zp = params->drv_data;

	params->drv_data = NULL;
	if (!zp)
		return;

	kvfree(zp->cdict_mem);
	kvfree(zp->ddict_mem);
	kfree(zp);
}

static int zstd_setup_params(struct zcomp_params *params)
{
	struct zstd_params *zp;
	ZSTD_compressionParameters prm;
	size_t sz;

	zp = kzalloc(sizeof(*zp), GFP_KERNEL);
	if (!zp)
		return -ENOMEM;

	params->drv_data = zp;
	if (params->level == ZCOMP_PARAM_NOT_SET) {
		params->level = ZSTD_BACKEND_DEFAULT_CLEVEL;
	} else if (params->level < 1 ||
		   params->level > ZSTD_maxCLevel()) {
		pr_err("invalid compression level %d\n", params->level);
		return -EINVAL;
	}

	zp->params = ZSTD_getParams(params->level, PAGE_SIZE,
				    params->dict_sz);

	if (params->dict_sz == 0)
		return 0;

	prm = ZSTD_getCParams(params->level, PAGE_SIZE, params->dict_sz);

	sz = ZSTD_CDictWorkspaceBound(prm);
	zp->cdict_mem = kvzalloc(sz, GFP_KERNEL);
	if (!zp->cdict_mem)
		return -ENOMEM;

	zp->cdict = ZSTD_initCDict(params->dict, params->dict_sz,
				   zp->params, zp->cdict_mem, sz);
	if (!zp->cdict)
		return -EINVAL;

	sz = ZSTD_DDictWorkspaceBound();
	zp->ddict_mem = kvzalloc(sz, GFP_KERNEL);
	if (!zp->ddict_mem)
		return -ENOMEM;

	zp->ddict = ZSTD_initDDict(params->dict, params->dict_sz,
				   zp->ddict_mem, sz);
	if (!zp->ddict)
		return -EINVAL;

	return 0;
}

static void zstd_destroy(struct zcomp_ctx *ctx)
{
	struct zstd_ctx *zctx = ctx->context;

	if (!zctx)
		return;

	/*
	 * cctx and dctx are emplaced in the workspace buffers allocated
	 * by zstd_create(), so freeing the buffers releases them.
	 */
	kvfree(zctx->cctx_mem);
	kvfree(zctx->dctx_mem);
	kfree(zctx);
}

static int zstd_create(struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	struct zstd_params *zp = params->drv_data;
	struct zstd_ctx *zctx;
	ZSTD_compressionParameters cprm;
	size_t sz;

	zctx = kzalloc(sizeof(*zctx), GFP_KERNEL);
	if (!zctx)
		return -ENOMEM;

	ctx->context = zctx;

	if (params->dict_sz == 0)
		cprm = zp->params.cParams;
	else
		cprm = ZSTD_getCParams(params->level, PAGE_SIZE,
				       params->dict_sz);

	sz = ZSTD_CCtxWorkspaceBound(cprm);
	zctx->cctx_mem = kvzalloc(sz, GFP_KERNEL);
	if (!zctx->cctx_mem)
		goto error;

	zctx->cctx = ZSTD_initCCtx(zctx->cctx_mem, sz);
	if (!zctx->cctx)
		goto error;

	sz = ZSTD_DCtxWorkspaceBound();
	zctx->dctx_mem = kvzalloc(sz, GFP_KERNEL);
	if (!zctx->dctx_mem)
		goto error;

	zctx->dctx = ZSTD_initDCtx(zctx->dctx_mem, sz);
	if (!zctx->dctx)
		goto error;

	return 0;

error:
	zstd_destroy(ctx);
	return -EINVAL;
}

static int zstd_compress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			 struct zcomp_req *req)
{
	struct zstd_params *zp = params->drv_data;
	struct zstd_ctx *zctx = ctx->context;
	size_t ret;

	if (params->dict_sz == 0)
		ret = ZSTD_compressCCtx(zctx->cctx, req->dst, req->dst_len,
					req->src, req->src_len,
					zp->params);
	else
		ret = ZSTD_compress_usingCDict(zctx->cctx, req->dst,
					       req->dst_len, req->src,
					       req->src_len, zp->cdict);
	if (ZSTD_isError(ret))
		return -EINVAL;
	req->dst_len = ret;
	return 0;
}

static int zstd_decompress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			   struct zcomp_req *req)
{
	struct zstd_params *zp = params->drv_data;
	struct zstd_ctx *zctx = ctx->context;
	size_t ret;

	if (params->dict_sz == 0)
		ret = ZSTD_decompressDCtx(zctx->dctx, req->dst,
					  req->dst_len, req->src,
					  req->src_len);
	else
		ret = ZSTD_decompress_usingDDict(zctx->dctx, req->dst,
						 req->dst_len, req->src,
						 req->src_len, zp->ddict);
	if (ZSTD_isError(ret))
		return -EINVAL;
	return 0;
}

const struct zcomp_ops backend_zstd = {
	.compress	= zstd_compress,
	.decompress	= zstd_decompress,
	.create_ctx	= zstd_create,
	.destroy_ctx	= zstd_destroy,
	.setup_params	= zstd_setup_params,
	.release_params	= zstd_release_params,
	.name		= "zstd",
};
