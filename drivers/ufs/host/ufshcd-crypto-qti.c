// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <ufs/ufshcd.h>
#include <ufs/ufshcd-crypto.h>
#include "ufs-qcom.h"
#include <soc/qcom/ice.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/blk-crypto.h>
#include <linux/major.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/random.h>
#include <linux/scatterlist.h>
#include <linux/workqueue.h>
#include <crypto/skcipher.h>

/*
 * a52 (Galaxy A52s, 2026-11-21): standard (raw) keys in the ICE are only used after a boot-time
 * known-answer test proved that this TrustZone programs them right: a random AES-256-XTS key with a
 * DUN above 2^32 decrypts 8 KiB of sda (READ ONLY, nothing is written) through the ICE, the kernel's
 * software xts(aes) decrypts the same raw sectors, both must match. Until the test passed every other
 * standard key waits (up to 30 s); on a failure the profile goes back to wrapped keys only (= the
 * blk-crypto-fallback on the CPU, the stock 6.12 behaviour) and keys that already got a native profile
 * fail with -EIO instead of ever writing wrongly encrypted data.
 */
static int a52_kat_fail;
module_param(a52_kat_fail, int, 0444);
MODULE_PARM_DESC(a52_kat_fail, "a52 test only: 1 = corrupt the software reference, 2 = every standard key program fails (a TZ that rejects raw keys)");
static int a52_kat_state;		/* 0 = not run / running, 1 = pass, -1 = fail */
module_param(a52_kat_state, int, 0444);
static DECLARE_COMPLETION(a52_kat_done);
static struct blk_crypto_key a52_kat_key;
static struct ufs_hba *a52_kat_hba;
static struct work_struct a52_kat_wk;

static int a52_kat_read(struct block_device *bdev, sector_t sec, struct page **pg, int n,
			const struct blk_crypto_key *key, u64 dun)
{
	u64 d[BLK_CRYPTO_DUN_ARRAY_SIZE] = { dun };
	struct bio *bio = bio_alloc(bdev, n, REQ_OP_READ | REQ_SYNC, GFP_KERNEL);
	int i, ret;

	if (!bio)
		return -ENOMEM;
	bio->bi_iter.bi_sector = sec;
	for (i = 0; i < n; i++)
		__bio_add_page(bio, pg[i], PAGE_SIZE, 0);
	if (key)
		bio_crypt_set_ctx(bio, key, d, GFP_KERNEL);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

static void a52_kat_fn(struct work_struct *w)
{
	const u64 dun0 = 0x123456789ULL;
	const sector_t sec = 8192;		/* 4 MiB into sda, read only */
	struct page *raw[2] = {}, *dec[2] = {};
	struct crypto_skcipher *tfm = NULL;
	struct skcipher_request *req = NULL;
	struct file *f = NULL;
	struct block_device *bdev;
	u8 key[64], *ref = NULL;
	const char *why = "no sda within 15 s";
	int i, ret = -ENODEV;

	for (i = 0; i < 150; i++) {
		f = bdev_file_open_by_dev(MKDEV(SCSI_DISK0_MAJOR, 0), BLK_OPEN_READ, NULL, NULL);
		if (!IS_ERR(f))
			break;
		f = NULL;
		msleep(100);
	}
	if (!f)
		goto out;
	bdev = file_bdev(f);
	why = "sda is not on this UFS host";
	if (bdev_get_queue(bdev)->crypto_profile != &a52_kat_hba->crypto_profile)
		goto out;
	why = "allocation";
	for (i = 0; i < 2; i++) {
		raw[i] = alloc_page(GFP_KERNEL);
		dec[i] = alloc_page(GFP_KERNEL);
		if (!raw[i] || !dec[i])
			goto out;
	}
	ref = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!ref)
		goto out;
	get_random_bytes(key, sizeof(key));
	why = "blk_crypto_init_key";
	ret = blk_crypto_init_key(&a52_kat_key, key, sizeof(key), BLK_CRYPTO_KEY_TYPE_STANDARD,
				  BLK_ENCRYPTION_MODE_AES_256_XTS, 8, PAGE_SIZE);
	if (ret)
		goto out;
	why = "standard keys not native on sda";
	ret = -EOPNOTSUPP;
	{	/* blk_crypto_config_supported_natively() is not exported: the same test on this host's profile */
		struct blk_crypto_profile *pr = &a52_kat_hba->crypto_profile;

		if (!(pr->key_types_supported & BLK_CRYPTO_KEY_TYPE_STANDARD) ||
		    !(pr->modes_supported[BLK_ENCRYPTION_MODE_AES_256_XTS] & PAGE_SIZE) ||
		    pr->max_dun_bytes_supported < 8)
			goto out;
	}
	why = "raw read";
	ret = a52_kat_read(bdev, sec, raw, 2, NULL, 0);
	if (ret)
		goto out;
	why = "ICE read";
	ret = a52_kat_read(bdev, sec, dec, 2, &a52_kat_key, dun0);
	blk_crypto_evict_key(bdev, &a52_kat_key);
	if (ret)
		goto out;
	why = "xts(aes)";
	tfm = crypto_alloc_skcipher("xts(aes)", 0, 0);
	if (IS_ERR(tfm)) {
		ret = PTR_ERR(tfm);
		tfm = NULL;
		goto out;
	}
	ret = crypto_skcipher_setkey(tfm, key, sizeof(key));
	req = ret ? NULL : skcipher_request_alloc(tfm, GFP_KERNEL);
	if (!req) {
		ret = ret ?: -ENOMEM;
		goto out;
	}
	for (i = 0; i < 2; i++) {
		DECLARE_CRYPTO_WAIT(wait);
		struct scatterlist src, dst;
		__le64 iv[2] = { cpu_to_le64(dun0 + i), 0 };

		sg_init_one(&src, page_address(raw[i]), PAGE_SIZE);
		sg_init_one(&dst, ref, PAGE_SIZE);
		skcipher_request_set_callback(req, CRYPTO_TFM_REQ_MAY_SLEEP, crypto_req_done, &wait);
		skcipher_request_set_crypt(req, &src, &dst, PAGE_SIZE, iv);
		ret = crypto_wait_req(crypto_skcipher_decrypt(req), &wait);
		if (ret)
			goto out;
		if (a52_kat_fail == 1)
			ref[17] ^= 0x5a;
		why = "ICE output differs from the AES-256-XTS reference";
		ret = -EBADMSG;
		if (memcmp(page_address(dec[i]), ref, PAGE_SIZE))
			goto out;
	}
	ret = 0;
out:
	memzero_explicit(key, sizeof(key));
	memzero_explicit(&a52_kat_key, sizeof(a52_kat_key));
	if (ret) {
		WRITE_ONCE(a52_kat_hba->crypto_profile.key_types_supported, BLK_CRYPTO_KEY_TYPE_HW_WRAPPED);
		WRITE_ONCE(a52_kat_state, -1);
		dev_err(a52_kat_hba->dev, "a52: ICE known-answer test FAILED (%s, %d): standard keys stay on the CPU fallback\n", why, ret);
	} else {
		WRITE_ONCE(a52_kat_state, 1);
		dev_info(a52_kat_hba->dev, "a52: ICE known-answer test passed (8 KiB, AES-256-XTS, 64-bit DUN): standard keys in the ICE\n");
	}
	complete_all(&a52_kat_done);
	skcipher_request_free(req);
	if (tfm)
		crypto_free_skcipher(tfm);
	kfree(ref);
	for (i = 0; i < 2; i++) {
		if (raw[i])
			__free_page(raw[i]);
		if (dec[i])
			__free_page(dec[i]);
	}
	if (f)
		fput(f);
}

/* Blk-crypto modes supported by UFS crypto */
static const struct ufs_crypto_alg_entry {
	enum ufs_crypto_alg ufs_alg;
	enum ufs_crypto_key_size ufs_key_size;
} ufs_crypto_algs[BLK_ENCRYPTION_MODE_MAX] = {
	[BLK_ENCRYPTION_MODE_AES_256_XTS] = {
		.ufs_alg = UFS_CRYPTO_ALG_AES_XTS,
		.ufs_key_size = UFS_CRYPTO_KEY_SIZE_256,
	},
};

static int ufshcd_qti_crypto_keyslot_program(struct blk_crypto_profile *profile,
					     const struct blk_crypto_key *key,
					     unsigned int slot)
{
	struct ufs_hba *hba =
		container_of(profile, struct ufs_hba, crypto_profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);
	const union ufs_crypto_cap_entry *ccap_array = hba->crypto_cap_array;
	const struct ufs_crypto_alg_entry *alg =
			&ufs_crypto_algs[key->crypto_cfg.crypto_mode];
	u8 data_unit_mask = key->crypto_cfg.data_unit_size / 512;
	int i;
	int cap_idx = -1;
	union ufs_crypto_cfg_entry cfg = {};
	int err;
	u8 ice_key_size;

	/* a52: standard keys only after the ICE known-answer test passed (the test's own key goes first) */
	if (key->crypto_cfg.key_type == BLK_CRYPTO_KEY_TYPE_STANDARD && key != &a52_kat_key &&
	    (!wait_for_completion_timeout(&a52_kat_done, 30 * HZ) || READ_ONCE(a52_kat_state) != 1))
		return -EIO;

	BUILD_BUG_ON(UFS_CRYPTO_KEY_SIZE_INVALID != 0);
	for (i = 0; i < hba->crypto_capabilities.num_crypto_cap; i++) {
		if (ccap_array[i].algorithm_id == alg->ufs_alg &&
		    ccap_array[i].key_size == alg->ufs_key_size &&
		    (ccap_array[i].sdus_mask & data_unit_mask)) {
			cap_idx = i;
			break;
		}
	}

	if (WARN_ON(cap_idx < 0))
		return -EOPNOTSUPP;

	cfg.data_unit_size = data_unit_mask;
	cfg.crypto_cap_idx = cap_idx;
	cfg.config_enable = UFS_CRYPTO_CONFIGURATION_ENABLE;

	if (key->crypto_cfg.key_type != BLK_CRYPTO_KEY_TYPE_HW_WRAPPED) {
		if (ccap_array[cap_idx].algorithm_id == UFS_CRYPTO_ALG_AES_XTS) {
			/* In XTS mode, the blk_crypto_key's size is already doubled */
			memcpy(cfg.crypto_key, key->raw, key->size / 2);
			memcpy(cfg.crypto_key + UFS_CRYPTO_KEY_MAX_SIZE / 2,
			       key->raw + key->size / 2, key->size / 2);
		} else {
			memcpy(cfg.crypto_key, key->raw, key->size);
		}
	}

	if (key->crypto_cfg.key_type == BLK_CRYPTO_KEY_TYPE_HW_WRAPPED)
		ice_key_size = QCOM_ICE_CRYPTO_KEY_SIZE_WRAPPED;
	else
		ice_key_size = QCOM_ICE_CRYPTO_KEY_SIZE_256;

	if (host->reset_in_progress) {
		pr_err("UFS host reset in progress, state = 0x%x\n",
		       hba->ufshcd_state);
		return -EINVAL;
	}

	ufshcd_hold(hba);
	if (key->crypto_cfg.key_type == BLK_CRYPTO_KEY_TYPE_HW_WRAPPED)
		err = qcom_ice_program_key_hwkm(host->ice,
						QCOM_ICE_CRYPTO_ALG_AES_XTS,
						ice_key_size, key,
						cfg.data_unit_size, slot);
	else if (a52_kat_fail == 2)	/* a52 test: a TrustZone that rejects raw keys */
		err = -EINVAL;
	else	/* a52: raw keys through the SCM ICE call (upstream ufs-qcom path; the hwkm call ignores them) */
		err = qcom_ice_program_key(host->ice, QCOM_ICE_CRYPTO_ALG_AES_XTS,
					   QCOM_ICE_CRYPTO_KEY_SIZE_256, key->raw,
					   cfg.data_unit_size, slot);
	if (err)
		pr_err("%s: error programming key, err = %d, slot = %d\n",
		       __func__, err, slot);

	ufshcd_release(hba);
	memzero_explicit(&cfg, sizeof(cfg));
	return err;
}

static int ufshcd_qti_crypto_keyslot_evict(struct blk_crypto_profile *profile,
					   const struct blk_crypto_key *key,
					   unsigned int slot)
{
	struct ufs_hba *hba =
		container_of(profile, struct ufs_hba, crypto_profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);
	int err = 0;

	if (host->reset_in_progress) {
		pr_err("UFS host reset in progress, state = 0x%x\n",
		       hba->ufshcd_state);
		return -EINVAL;
	}

	ufshcd_hold(hba);
	err = qcom_ice_evict_key(host->ice, slot);
	if (err)
		pr_err("%s: error evicting key, err = %d, slot = %d\n",
		       __func__, err, slot);

	ufshcd_release(hba);
	return err;
}

static int ufshcd_qti_crypto_derive_sw_secret(struct blk_crypto_profile *profile,
					      const u8 wkey[], size_t wkey_size,
					      u8 sw_secret[BLK_CRYPTO_SW_SECRET_SIZE])
{
	struct ufs_hba *hba =
		container_of(profile, struct ufs_hba, crypto_profile);
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);
	int err;

	ufshcd_hold(hba);
	err = qcom_ice_derive_sw_secret(host->ice, wkey, wkey_size, sw_secret);
	if (err)
		pr_err("%s: error deriving software secret, err = %d\n",
		       __func__, err);

	ufshcd_release(hba);

	return err;
}

static const struct blk_crypto_ll_ops ufshcd_qti_crypto_ops = {
	.keyslot_program	= ufshcd_qti_crypto_keyslot_program,
	.keyslot_evict		= ufshcd_qti_crypto_keyslot_evict,
	.derive_sw_secret	= ufshcd_qti_crypto_derive_sw_secret,
};

static enum blk_crypto_mode_num
ufshcd_find_blk_crypto_mode(union ufs_crypto_cap_entry cap)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ufs_crypto_algs); i++) {
		BUILD_BUG_ON(UFS_CRYPTO_KEY_SIZE_INVALID != 0);
		if (ufs_crypto_algs[i].ufs_alg == cap.algorithm_id &&
		    ufs_crypto_algs[i].ufs_key_size == cap.key_size) {
			return i;
		}
	}
	return BLK_ENCRYPTION_MODE_INVALID;
}

/**
 * ufshcd_hba_init_crypto_capabilities - Read crypto capabilities, init crypto
 *					 fields in hba
 * @hba: Per adapter instance
 *
 * Return: 0 if crypto was initialized or is not supported, else a -errno value.
 */
/* a52 (Galaxy A52s, 2026-11-21): advertise standard keys when ICE is in legacy mode */
static bool a52_raw_keys;
module_param(a52_raw_keys, bool, 0444);
MODULE_PARM_DESC(a52_raw_keys, "a52: native inline crypto for standard (raw) keys when ICE is in legacy mode (default 0)");

int ufshcd_qti_hba_init_crypto_capabilities(struct ufs_hba *hba)
{
	struct ufs_qcom_host *host = ufshcd_get_variant(hba);
	int cap_idx;
	int err = 0;
	enum blk_crypto_mode_num blk_mode_num;

	/*
	 * Don't use crypto if either the hardware doesn't advertise the
	 * standard crypto capability bit *or* if the vendor specific driver
	 * hasn't advertised that crypto is supported.
	 */

	if (!(ufshcd_readl(hba, REG_CONTROLLER_CAPABILITIES) &
			   MASK_CRYPTO_SUPPORT))
		goto out;

	if (!(hba->caps & UFSHCD_CAP_CRYPTO))
		goto out;

	hba->crypto_capabilities.reg_val =
			cpu_to_le32(ufshcd_readl(hba, REG_UFS_CCAP));
	hba->crypto_cfg_register =
		(u32)hba->crypto_capabilities.config_array_ptr * 0x100;
	hba->crypto_cap_array =
		devm_kcalloc(hba->dev, hba->crypto_capabilities.num_crypto_cap,
			     sizeof(hba->crypto_cap_array[0]), GFP_KERNEL);
	if (!hba->crypto_cap_array) {
		err = -ENOMEM;
		goto out;
	}

	/* The actual number of configurations supported is (CFGC+1) */
	err = devm_blk_crypto_profile_init(hba->dev, &hba->crypto_profile,
					   hba->crypto_capabilities.config_count + 1);
	if (err)
		goto out;

	hba->crypto_profile.ll_ops = ufshcd_qti_crypto_ops;
	/* UFS only supports 8 bytes for any DUN */
	hba->crypto_profile.max_dun_bytes_supported = 8;
	hba->crypto_profile.key_types_supported = BLK_CRYPTO_KEY_TYPE_HW_WRAPPED;
	/* a52: standard (raw) keys natively when ICE runs in legacy mode, as on 5.4 (else blk-crypto-fallback) */
	if (a52_raw_keys && host->ice && !qcom_ice_hwkm_supported(host->ice)) {
		hba->crypto_profile.key_types_supported = BLK_CRYPTO_KEY_TYPE_STANDARD;
		dev_info(hba->dev, "a52: inline crypto for standard (raw) keys (ICE legacy mode), known-answer test queued\n");
		a52_kat_hba = hba;
		INIT_WORK(&a52_kat_wk, a52_kat_fn);
		queue_work(system_unbound_wq, &a52_kat_wk);
	}
	hba->crypto_profile.dev = hba->dev;

	/*
	 * Cache all the UFS crypto capabilities and advertise the supported
	 * crypto modes and data unit sizes to the block layer.
	 */
	for (cap_idx = 0; cap_idx < hba->crypto_capabilities.num_crypto_cap;
	     cap_idx++) {
		hba->crypto_cap_array[cap_idx].reg_val =
			cpu_to_le32(ufshcd_readl(hba,
						 REG_UFS_CRYPTOCAP +
						 cap_idx * sizeof(__le32)));
		blk_mode_num =
			ufshcd_find_blk_crypto_mode(hba->crypto_cap_array[cap_idx]);
		if (blk_mode_num != BLK_ENCRYPTION_MODE_INVALID)
			hba->crypto_profile.modes_supported[blk_mode_num] |=
				hba->crypto_cap_array[cap_idx].sdus_mask * 512;
	}

	return 0;

out:
	/* Indicate that init failed by clearing UFSHCD_CAP_CRYPTO */
	hba->caps &= ~UFSHCD_CAP_CRYPTO;
	return err;
}
EXPORT_SYMBOL_GPL(ufshcd_qti_hba_init_crypto_capabilities);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("UFS Crypto ops QTI implementation");
