// SPDX-License-Identifier: GPL-2.0
#include <linux/verification.h>
#include <linux/key.h>
#include <linux/cred.h>
#include "tgpu.h"
#include "fw_cert.h"

/* Only the embedded firmware certificate is accepted. The signing key is
 * separate from the Linux module key and is never included in the image. */
int tgpu_load_firmware(struct tgpu_card *d)
{
    struct device *dev = &d->pci->dev;
    const struct firmware *sig;
    struct key *ring;
    key_ref_t key;
    int ret;

    ret = request_firmware(&d->fw, "tgpu/rv32.bin", dev);
    if (ret)
        return ret;
    ret = request_firmware(&sig, "tgpu/rv32.p7s", dev);
    if (ret)
        goto out;
    ret = -EINVAL;
    if (!d->fw->size || d->fw->size != GPU_KERNEL_COUNT * PAGE64)
        goto put_sig;
    ring = keyring_alloc(".tgpu", GLOBAL_ROOT_UID, GLOBAL_ROOT_GID,
                         current_cred(), KEY_POS_ALL, KEY_ALLOC_NOT_IN_QUOTA,
                         NULL, NULL);
    if (IS_ERR(ring)) {
        ret = PTR_ERR(ring);
        goto put_sig;
    }
    key = key_create_or_update(make_key_ref(ring, true), "asymmetric", NULL,
                               tgpu_fw_cert, sizeof(tgpu_fw_cert), KEY_POS_ALL,
                               KEY_ALLOC_NOT_IN_QUOTA);
    if (IS_ERR(key)) {
        ret = PTR_ERR(key);
    } else {
        key_ref_put(key);
        ret = verify_pkcs7_signature(d->fw->data, d->fw->size, sig->data,
                sig->size, ring, VERIFYING_FIRMWARE_SIGNATURE, NULL, NULL);
    }
    key_put(ring);
put_sig:
    release_firmware(sig);
out:
    if (ret)
        release_firmware(d->fw);
    return ret;
}
