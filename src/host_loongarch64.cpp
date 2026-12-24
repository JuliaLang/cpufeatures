// Host CPU detection for LoongArch64 (Linux).
// Standalone - no LLVM runtime dependency.
// Uses getauxval(AT_HWCAP) and user-space cpucfg instructions,
// matching LLVM's llvm/lib/TargetParser/Host.cpp.

#include "target_tables_loongarch64.h"
#include "target_parsing.h"

#include <cstdint>
#include <string>

#ifdef __linux__
#include <sys/auxv.h>
#include <asm/hwcap.h>

// Compatibility fallbacks for older kernel headers / cross-compilation.
#ifndef HWCAP_LOONGARCH_CPUCFG
#define HWCAP_LOONGARCH_CPUCFG   (1UL << 0)
#endif
#ifndef HWCAP_LOONGARCH_LAM
#define HWCAP_LOONGARCH_LAM      (1UL << 1)
#endif
#ifndef HWCAP_LOONGARCH_UAL
#define HWCAP_LOONGARCH_UAL      (1UL << 2)
#endif
#ifndef HWCAP_LOONGARCH_FPU
#define HWCAP_LOONGARCH_FPU      (1UL << 3)
#endif
#ifndef HWCAP_LOONGARCH_LSX
#define HWCAP_LOONGARCH_LSX      (1UL << 4)
#endif
#ifndef HWCAP_LOONGARCH_LASX
#define HWCAP_LOONGARCH_LASX     (1UL << 5)
#endif
#ifndef HWCAP_LOONGARCH_CRC32
#define HWCAP_LOONGARCH_CRC32    (1UL << 6)
#endif
#ifndef HWCAP_LOONGARCH_COMPLEX
#define HWCAP_LOONGARCH_COMPLEX  (1UL << 7)
#endif
#ifndef HWCAP_LOONGARCH_CRYPTO
#define HWCAP_LOONGARCH_CRYPTO   (1UL << 8)
#endif
#ifndef HWCAP_LOONGARCH_LVZ
#define HWCAP_LOONGARCH_LVZ      (1UL << 9)
#endif
#ifndef HWCAP_LOONGARCH_LBT_X86
#define HWCAP_LOONGARCH_LBT_X86  (1UL << 10)
#endif
#ifndef HWCAP_LOONGARCH_LBT_ARM
#define HWCAP_LOONGARCH_LBT_ARM  (1UL << 11)
#endif
#ifndef HWCAP_LOONGARCH_LBT_MIPS
#define HWCAP_LOONGARCH_LBT_MIPS (1UL << 12)
#endif

#if defined(__loongarch__)
static inline uint32_t read_cpucfg(uint32_t word) {
    uint32_t val;
    __asm__("cpucfg %0, %1" : "=r"(val) : "r"(word));
    return val;
}
#endif
#endif // __linux__

namespace tp {

const std::string &get_host_cpu_name() {
    static std::string cpu_name;
    if (!cpu_name.empty())
        return cpu_name;

    const char *name = nullptr;
#if defined(__linux__) && defined(__loongarch__)
    unsigned long hwcap = getauxval(AT_HWCAP);
    if (hwcap & HWCAP_LOONGARCH_CPUCFG) {
        // Refer to PRID_SERIES_MASK in Linux arch/loongarch/include/asm/cpu.h,
        // matching LLVM's sys::getHostCPUName().
        uint32_t prid = read_cpucfg(0);
        switch (prid & 0xf000) {
        case 0xc000: // Loongson 64-bit, 4-issue
            name = "la464";
            break;
        case 0xd000: // Loongson 64-bit, 6-issue
            name = "la664";
            break;
        default:
            break;
        }
    }
#endif
    if (!name || !find_cpu(name))
        name = "generic-la64";
    cpu_name = name;
    return cpu_name;
}

FeatureBits detect_host_features() {
    FeatureBits features{};
    apply_host_baseline(&features);

#if defined(__linux__) && defined(__loongarch__)
    unsigned long hwcap = getauxval(AT_HWCAP);
    if (hwcap == 0)
        return features;

    FeatureBits to_enable{}, to_disable{};
    auto set_feat = [&](unsigned bit, bool present) {
        feature_set(present ? &to_enable : &to_disable, bit);
    };

    // Features requiring OS kernel context-switch / trap support (via AT_HWCAP)
    set_feat(FEAT_UAL,  (hwcap & HWCAP_LOONGARCH_UAL) != 0);
    set_feat(FEAT_LSX,  (hwcap & HWCAP_LOONGARCH_LSX) != 0);
    set_feat(FEAT_LASX, (hwcap & HWCAP_LOONGARCH_LASX) != 0);
    set_feat(FEAT_LBT,  (hwcap & (HWCAP_LOONGARCH_LBT_X86 |
                                  HWCAP_LOONGARCH_LBT_ARM |
                                  HWCAP_LOONGARCH_LBT_MIPS)) != 0);

    bool has_fpu = (hwcap & HWCAP_LOONGARCH_FPU) != 0;
    if (hwcap & HWCAP_LOONGARCH_CPUCFG) {
        uint32_t cpucfg2 = read_cpucfg(2);
        uint32_t cpucfg3 = read_cpucfg(3);

        set_feat(FEAT_F,         has_fpu && (cpucfg2 & (1U << 1)) != 0); // CPUCFG.2.FP_SP
        set_feat(FEAT_D,         has_fpu && (cpucfg2 & (1U << 2)) != 0); // CPUCFG.2.FP_DP
        set_feat(FEAT_FRECIPE,   (cpucfg2 & (1U << 25)) != 0);           // CPUCFG.2.FRECIPE
        set_feat(FEAT_DIV32,     (cpucfg2 & (1U << 26)) != 0);           // CPUCFG.2.DIV32
        set_feat(FEAT_LAM_BH,    (cpucfg2 & (1U << 27)) != 0);           // CPUCFG.2.LAM_BH
        set_feat(FEAT_LAMCAS,    (cpucfg2 & (1U << 28)) != 0);           // CPUCFG.2.LAMCAS
        set_feat(FEAT_SCQ,       (cpucfg2 & (1U << 30)) != 0);           // CPUCFG.2.SCQ
        set_feat(FEAT_LD_SEQ_SA, (cpucfg3 & (1U << 23)) != 0);           // CPUCFG.3.LD_SEQ_SA
    } else {
        set_feat(FEAT_F,         has_fpu);
        set_feat(FEAT_D,         has_fpu);
        set_feat(FEAT_FRECIPE,   false);
        set_feat(FEAT_DIV32,     false);
        set_feat(FEAT_LAM_BH,    false);
        set_feat(FEAT_LAMCAS,    false);
        set_feat(FEAT_SCQ,       false);
        set_feat(FEAT_LD_SEQ_SA, false);
    }

    apply_feature_delta(&features, to_enable, to_disable);
#endif

    return features;
}

const char *const *get_host_feature_detection(HostFeatureDetectionKind kind) {
    static const char *empty[] = { nullptr };

    switch (kind) {
    case HOST_FEATURE_DETECTABLE: {
#ifdef __linux__
        static const char *names[] = {
            "f",
            "d",
            "ual",
            "lsx",
            "lasx",
            "lbt",
            "frecipe",
            "div32",
            "lam-bh",
            "lamcas",
            "scq",
            "ld-seq-sa",
            nullptr
        };
        return names;
#else
        return empty;
#endif
    }
    case HOST_FEATURE_IMPLIED:
        return empty;
    case HOST_FEATURE_BASELINE: {
        static const char *baseline[] = {
            "64bit",
            "32s",
            nullptr
        };
        return baseline;
    }
    case HOST_FEATURE_UNDETECTABLE: {
        static const char *names[] = {
            "32bit", // LA32 ISA not applicable on LA64 hosts
            nullptr
        };
        return names;
    }
    }
    return empty;
}

} // namespace tp
