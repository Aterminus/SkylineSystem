// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * pool_preinspected_test.cpp —— KmodPoolAddPreinspected 回归测试
 * ----------------------------------------------------------------------------
 * 覆盖与 KmodPoolAddEx 一致的池语义：登记成功、同 (name,version) 去重、
 * 多版本共存、坏清单拒绝、空清单/过小 blob 拒绝；不重解析 ELF。
 * ==========================================================================*/
#include <kmod/kmod_internal.h>
#include "test_common.h"

#include <string.h>
#include <vector>

namespace {

kmod_manifest_t make_test_manifest(const char *name, const char *version)
{
    kmod_manifest_t m;
    memset(&m, 0, sizeof(m));
    m.magic = KMOD_MANIFEST_MAGIC;
    m.abi_version = KMOD_ABI_VERSION;
    m.tier = KMOD_TIER_IMPL;
    m.flags = 0;
    strncpy(m.name, name, KMOD_NAME_MAX - 1);
    m.name[KMOD_NAME_MAX - 1] = '\0';
    strncpy(m.version, version, KMOD_VERSION_MAX - 1);
    m.version[KMOD_VERSION_MAX - 1] = '\0';
    return m;
}

} /* namespace */

extern "C" int32_t test_pool_preinspected_run(void)
{
    /* 占位 blob：Preinspected 路径不解析 ELF，只要求 size >= 清单尺寸。 */
    std::vector<uint8_t> blob(sizeof(kmod_manifest_t), 0xAB);

    /* 1) 合法清单：登记成功且可按名/版本查到。 */
    kmod_manifest_t man = make_test_manifest("vendor.pool.preinspect", "1.0.0");
    int32_t rc = KmodPoolAddPreinspected(blob.data(), blob.size(), false, false, &man);
    KCHECK(rc >= 0);
    KCHECK(KmodPoolFind("vendor.pool.preinspect", "1.0.0") >= 0);

    /* 2) 同 (name,version) 重复登记 → EXISTS，语义与 KmodPoolAddEx 一致。 */
    rc = KmodPoolAddPreinspected(blob.data(), blob.size(), false, false, &man);
    KCHECK_EQ(rc, KMOD_ERR_EXISTS);

    /* 3) 同名新版本可共存。 */
    kmod_manifest_t man2 = make_test_manifest("vendor.pool.preinspect", "2.0.0");
    rc = KmodPoolAddPreinspected(blob.data(), blob.size(), false, false, &man2);
    KCHECK(rc >= 0);
    KCHECK(KmodPoolFind("vendor.pool.preinspect", "2.0.0") >= 0);

    /* 4) 坏 magic：清单机械校验拒绝，负错误码。 */
    kmod_manifest_t bad = make_test_manifest("vendor.pool.badmagic", "1.0.0");
    bad.magic = 0xDEADBEEFu;
    rc = KmodPoolAddPreinspected(blob.data(), blob.size(), false, false, &bad);
    KCHECK_ERR(rc);

    /* 5) 空清单 → INVAL。 */
    rc = KmodPoolAddPreinspected(blob.data(), blob.size(), false, false, nullptr);
    KCHECK_EQ(rc, KMOD_ERR_INVAL);

    /* 6) blob 过小 → FORMAT。 */
    std::vector<uint8_t> tiny(8, 0);
    rc = KmodPoolAddPreinspected(tiny.data(), tiny.size(), false, false, &man);
    KCHECK_EQ(rc, KMOD_ERR_FORMAT);

    return 0;
}
