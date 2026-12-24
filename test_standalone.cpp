// Test the standalone target parsing library - NO LLVM dependency!
//
// Organized as three sections:
//   1. Host detection — get_host_*() / build_feature_string() /
//      get_host_feature_detection() invariants.
//   2. Sysimage things — parser, resolve_targets_for_llvm, feature diff,
//      Julia CI target strings, sysimg matching, serialization, target
//      matching.
//   3. Cross-arch — focused sample of the cross_*() API surface.

// Include the right table for the host architecture
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include "target_tables_x86_64.h"
#elif defined(__aarch64__) || defined(_M_ARM64)
#include "target_tables_aarch64.h"
#elif defined(__riscv) && __riscv_xlen == 64
#include "target_tables_riscv64.h"
#elif defined(__loongarch__) && __loongarch_grlen == 64
#include "target_tables_loongarch64.h"
#endif
#include "target_parsing.h"
#include "cross_arch.h"

#include <string>
#include <cstdio>
#include <cstring>

int main() {
    printf("=== Standalone Target Parsing Library Test ===\n");
    printf("No LLVM runtime dependency!\n");
    printf("Database: %u features, %u CPUs\n", tp::num_features, tp::num_cpus);

    int failures = 0;
    auto check = [&](bool cond, const char *msg) {
        if (!cond) { printf("  FAIL: %s\n", msg); failures++; }
    };

    // === 1. Host detection ===
    auto host_cpu = tp::get_host_cpu_name();
    auto host_feats = tp::get_host_features();
    printf("Host: %s (%u features)\n",
           host_cpu.c_str(), tp::feature_popcount(&host_feats));

    printf("\n--- build_feature_string filtering ---\n");
    {
        // build_feature_string should not include non-hw features
        // (tuning hints like fast-variable-crosslane-shuffle).
        auto feat_str = tp::build_feature_string(host_feats);
        check(!feat_str.empty(), "host feature string should not be empty");
        for (unsigned i = 0; i < tp::num_features; i++) {
            if (tp::feature_table[i].is_hw) continue;
            if (tp::feature_table[i].is_uarch) continue;
            std::string enable_name = std::string("+") + tp::feature_table[i].name;
            std::string disable_name = std::string("-") + tp::feature_table[i].name;
            bool found = (feat_str.find(enable_name)  != std::string::npos ||
                          feat_str.find(disable_name) != std::string::npos);
            check(!found,
                  (std::string("non-hw / non-uarch feature '") + tp::feature_table[i].name +
                   "' should not appear in build_feature_string").c_str());
        }
        printf("  OK\n");
    }

    // Every name in the host-detection lists must resolve to a real HW
    // feature (not an unknown name, not a featureset umbrella).
    printf("\n--- host detection HW-only ---\n");
    {
        auto check_list = [&](tp::HostFeatureDetectionKind kind, const char *desc) {
            for (const char *const *p = tp::get_host_feature_detection(kind); *p; p++) {
                const tp::FeatureEntry *fe = tp::find_feature(*p);
                check(fe != nullptr,
                      (std::string(desc) + " feature '" + *p +
                       "' should be in the feature table").c_str());
                if (!fe) continue;
                check(fe->is_hw,
                      (std::string(desc) + " feature '" + *p +
                       "' should be is_hw=1").c_str());
                check(!fe->is_featureset,
                      (std::string(desc) + " feature '" + *p +
                       "' should not be a featureset umbrella").c_str());
            }
        };
        check_list(tp::HOST_FEATURE_DETECTABLE,   "detectable");
        check_list(tp::HOST_FEATURE_BASELINE,     "baseline");
        check_list(tp::HOST_FEATURE_UNDETECTABLE, "undetectable");
        check_list(tp::HOST_FEATURE_IMPLIED,      "implied");
        printf("  OK\n");
    }

    printf("\n--- HW feature detection coverage ---\n");
    {
        tp::FeatureBits detectable{}, baseline{}, undetectable{}, implied_only{};
        // Names are vetted by the sub-section above; re-check for null here so a
        // name dropped by a table regeneration reports a failure rather than
        // crashing (which would lose the buffered diagnostics above).
        auto collect = [&](tp::HostFeatureDetectionKind kind, const char *desc,
                           tp::FeatureBits *into, bool assert_is_hw = false) {
            for (const char *const *p = tp::get_host_feature_detection(kind); *p; p++) {
                const tp::FeatureEntry *fe = tp::find_feature(*p);
                check(fe != nullptr,
                      (std::string(desc) + " feature '" + *p +
                       "' should be in the feature table").c_str());
                if (!fe) continue;
                // Belt-and-suspenders: baseline names already vetted by the
                // sub-section above, but assert is_hw here too (the cheaper
                // up-front check covers the case where this section runs alone).
                if (assert_is_hw)
                    check(fe->is_hw,
                          (std::string(desc) + " feature '" + *p +
                           "' must be is_hw=1").c_str());
                feature_set(into, fe->bit);
            }
        };
        collect(tp::HOST_FEATURE_DETECTABLE,   "detectable",   &detectable);
        collect(tp::HOST_FEATURE_BASELINE,     "baseline",     &baseline, true);
        collect(tp::HOST_FEATURE_UNDETECTABLE, "undetectable", &undetectable);
        collect(tp::HOST_FEATURE_IMPLIED,      "implied",      &implied_only);

        // Any implied detectable HW bit should also be detectable or baseline.
        tp::FeatureBits implied = detectable;
        _expand_entailed_enable_bits(&implied);
        for (unsigned i = 0; i < tp::num_features; i++) {
            const tp::FeatureEntry *fe = &tp::feature_table[i];
            if (tp::feature_test(&implied, fe->bit) &&
                !tp::feature_test(&detectable, fe->bit) &&
                !tp::feature_test(&baseline, fe->bit) &&
                !tp::feature_test(&implied_only, fe->bit)) {
#if defined(__aarch64__)
                if (strcmp(fe->name, "chk") == 0) // chk does not need to be detected (in our blacklist)
                    continue;
#endif
                check(false, (std::string("'") + fe->name +
                              "' is implied by a detectable HW bit but is not "
                              "itself detectable or baseline").c_str());
            }
        }

        // A name is only allowed in the implied list if something detectable
        // actually implies it — otherwise it is simply uncovered.
        tp::FeatureBits reachable = detectable;
        _expand_entailed_enable_bits(&reachable);
        for (unsigned i = 0; i < tp::num_features; i++) {
            const tp::FeatureEntry *fe = &tp::feature_table[i];
            if (tp::feature_test(&implied_only, fe->bit) &&
                !tp::feature_test(&reachable, fe->bit))
                check(false, (std::string("'") + fe->name +
                              "' is listed as implied, but nothing detectable "
                              "implies it").c_str());
        }

        // Every non-featureset HW bit must be in exactly one of
        // baseline / detectable / undetectable / implied.
        tp::FeatureBits categorized{};
        check(!feature_intersects(&detectable, &baseline),
              "baseline and detectable must be disjoint");
        feature_or(&categorized, &baseline);
        feature_or(&categorized, &detectable);
        check(!feature_intersects(&categorized, &undetectable),
              "baseline/detectable and undetectable must be disjoint");
        feature_or(&categorized, &undetectable);
        check(!feature_intersects(&categorized, &implied_only),
              "implied and the other categories must be disjoint");
        feature_or(&categorized, &implied_only);

        bool any_missing = false;
        for (unsigned i = 0; i < tp::num_features; i++) {
            if (!tp::feature_table[i].is_hw) continue;
            if (tp::feature_table[i].is_featureset) continue;
            if (tp::feature_table[i].is_privileged) continue;
            if (!tp::feature_test(&categorized, tp::feature_table[i].bit)) {
                check(false, (std::string("HW feature '") +
                              tp::feature_table[i].name +
                              "' is unhandled").c_str());
                any_missing = true;
            }
        }
        if (any_missing) {
            printf("    HW features must be categorized as:\n"
                   "      - baseline      (always present)\n"
                   "      - detectable    (has a runtime probe)\n"
                   "      - undetectable  (no runtime probe, unsafe to enable)\n"
                   "      - implied       (entailed by a detectable feature)\n"
                   "      - featureset    (only groups other features)\n");
        }
        printf("  %s\n", any_missing ? "FAILED" : "OK");
    }

    // Per-platform baseline CPU: any host on this platform/arch is expected
    // to expose at least these features at runtime detection.
#if defined(__x86_64__) || defined(_M_X64)
    const char *baseline_cpu = "haswell";
#elif defined(__aarch64__) || defined(_M_ARM64)
  #if defined(__APPLE__)
    const char *baseline_cpu = "apple-m1";
  #else
    const char *baseline_cpu = "cortex-a57";
  #endif
#elif defined(__riscv) && __riscv_xlen == 64
    const char *baseline_cpu = "generic-rv64";
#elif defined(__loongarch__) && __loongarch_grlen == 64
    const char *baseline_cpu = "generic-la64";
#else
    const char *baseline_cpu = nullptr;
#endif
    printf("\n--- Detected features cover baseline CPU ---\n");
    {
        if (!baseline_cpu || !tp::find_cpu(baseline_cpu)) {
            printf("  SKIP (no baseline for this platform)\n");
        } else {
            auto sysimg_specs = tp::resolve_targets_for_llvm(baseline_cpu);
            auto host_specs = tp::resolve_targets_for_llvm("native");
            check(!host_specs.empty(), "native should produce at least 1 spec");
            if (!host_specs.empty()) {
                auto match = tp::match_targets(sysimg_specs, host_specs[0]);
                check(match.best_idx == 0,
                      (std::string("detected host should match baseline CPU '") +
                       baseline_cpu + "' (got idx=" + std::to_string(match.best_idx) + ")").c_str());
                if (match.best_idx == 0) {
                    printf("  OK (baseline=%s)\n", baseline_cpu);
                } else {
                    tp::FeatureBits missing;
                    tp::feature_and_out(&missing,
                                    &sysimg_specs[0].en_features,
                                    &host_specs[0].dis_features);
                    printf("    features in %s but missing from host detection:\n",
                           baseline_cpu);
                    for (unsigned i = 0; i < tp::num_features; i++) {
                        if (tp::feature_test(&missing, tp::feature_table[i].bit))
                            printf("      %s\n", tp::feature_table[i].name);
                    }
                }
            }
        }
    }

    // === 2. Sysimage things ===

    // Parse-only Julia CI tests — host-arch-independent. These run the
    // parser so the aarch64 strings are validated even from an x86 host
    // (and vice-versa).
    printf("\n--- Parse-only Julia CI strings ---\n");
    {
        // x86_64
        auto parsed = tp::parse_target_string(
            "generic;sandybridge,-xsaveopt,clone_all;haswell,-rdrnd,base(1);x86-64-v4,-rdrnd,base(1)");
        check(parsed.size() == 4, "x86_64 CI parse: should parse 4 targets");
        if (parsed.size() == 4) {
            check(parsed[0].cpu_name == "generic", "x86_64 CI parse: spec[0] should be generic");
            check(parsed[1].cpu_name == "sandybridge", "x86_64 CI parse: spec[1] should be sandybridge");
            check(parsed[2].cpu_name == "haswell", "x86_64 CI parse: spec[2] should be haswell");
            check(parsed[3].cpu_name == "x86-64-v4", "x86_64 CI parse: spec[3] should be x86-64-v4");
            check(parsed[1].flags & tp::TF_CLONE_ALL, "x86_64 CI parse: sandybridge clone_all");
            check(parsed[2].base == 1, "x86_64 CI parse: haswell base should be 1");
            check(parsed[3].base == 1, "x86_64 CI parse: x86-64-v4 base should be 1");
            check(parsed[1].extra_features.size() == 1 && parsed[1].extra_features[0] == "-xsaveopt",
                  "x86_64 CI parse: sandybridge -xsaveopt");
            check(parsed[2].extra_features.size() == 1 && parsed[2].extra_features[0] == "-rdrnd",
                  "x86_64 CI parse: haswell -rdrnd");
            check(parsed[3].extra_features.size() == 1 && parsed[3].extra_features[0] == "-rdrnd",
                  "x86_64 CI parse: v4 -rdrnd");
        }
    }
    {
        // i686
        auto parsed = tp::parse_target_string("pentium4");
        check(parsed.size() == 1, "i686 CI parse: should parse 1 target");
        if (parsed.size() == 1)
            check(parsed[0].cpu_name == "pentium4", "i686 CI parse: spec[0] should be pentium4");
    }
    {
        // RISC-V target from Julia's build documentation. Julia's historical
        // parser treats bare feature names as enabled.
        auto parsed = tp::parse_target_string("generic-rv64,i,m,a,f,d,zicsr,zifencei,c");
        check(parsed.size() == 1, "riscv64 parse: should parse 1 target");
        if (parsed.size() == 1) {
            check(parsed[0].cpu_name == "generic-rv64", "riscv64 parse: spec[0] should be generic-rv64");
            const std::vector<std::string> expected = {
                "+i", "+m", "+a", "+f", "+d", "+zicsr", "+zifencei", "+c"
            };
            check(parsed[0].extra_features == expected,
                  "riscv64 parse: bare features should be enabled");
        }
    }
    {
        // aarch64 macOS
        auto parsed = tp::parse_target_string("generic;apple-m1,clone_all");
        check(parsed.size() == 2, "aarch64 mac CI parse: should parse 2 targets");
        if (parsed.size() == 2) {
            check(parsed[0].cpu_name == "generic", "aarch64 mac CI parse: first should be generic");
            check(parsed[1].cpu_name == "apple-m1", "aarch64 mac CI parse: second should be apple-m1");
            check(parsed[1].flags & tp::TF_CLONE_ALL, "aarch64 mac CI parse: apple-m1 clone_all");
        }
    }
    {
        // aarch64 Linux
        auto parsed = tp::parse_target_string(
            "generic;cortex-a57;thunderx2t99;carmel,clone_all;apple-m1,base(3);neoverse-512tvb,base(3)");
        check(parsed.size() == 6, "aarch64 linux CI parse: should parse 6 targets");
        if (parsed.size() == 6) {
            check(parsed[3].cpu_name == "carmel", "aarch64 linux CI parse: target[3] should be carmel");
            check(parsed[3].flags & tp::TF_CLONE_ALL, "aarch64 linux CI parse: carmel clone_all");
            check(parsed[4].base == 3, "aarch64 linux CI parse: apple-m1 base should be 3");
            check(parsed[5].base == 3, "aarch64 linux CI parse: neoverse-512tvb base should be 3");
        }
    }
    printf("  OK\n");

    printf("\n--- Deserializing damaged target data ---\n");
    {
        std::vector<tp::LLVMTargetSpec> specs(2);
        specs[0].cpu_name = "generic";
        specs[1].cpu_name = "native";
        specs[1].ext_features = "+foo";
        specs[1].base = 0;
        auto blob = tp::serialize_targets(specs);
        auto out = tp::deserialize_targets(blob.data(), blob.size());
        check(out && out->size() == 2 && (*out)[1].cpu_name == "native" &&
              (*out)[1].ext_features == "+foo",
              "bounded read of intact data");
        for (size_t n = 0; n < blob.size(); n++) {
            std::vector<uint8_t> cut(blob.begin(), blob.begin() + n);
            check(!tp::deserialize_targets(cut.data(), cut.size()),
                  ("data cut to " + std::to_string(n) + " bytes should be rejected").c_str());
        }
        auto longer = blob;
        longer.push_back(0);
        check(!tp::deserialize_targets(longer.data(), longer.size()),
              "data with a byte left over should be rejected");
        // the target count, the first feature word count, the last string length
        for (size_t off : {size_t(0), size_t(12), blob.size() - 8}) {
            auto bad = blob;
            bad[off + 3] = 0x7f;
            check(!tp::deserialize_targets(bad.data(), bad.size()),
                  ("huge count at offset " + std::to_string(off) + " should be rejected").c_str());
        }
    }
    printf("  OK\n");

    // CPU models may imply defaults that cannot be used at runtime due to gaps in a
    // platform's feature detection. Windows AArch64 is a major culprit.
    //
    // To prevent accidentally generating images that are not usable (on any machine),
    // target resolution for LLVM must filter CPU model implications for undetectable
    // features. Essentially, no CPU model should add undetectable default features.
    //
    // We continue to respect explicit feature overrides, even when they imply that the
    // resulting image is never loadable at runtime on this OS-arch combination.
    printf("\n--- undetectable masking (CPU defaults) ---\n");
    {
        // probe_backed = every feature this platform can vouch for at runtime,
        // either because a probe reports it (detectable) or because the ABI
        // guarantees it (baseline).
        tp::FeatureBits probe_backed{};
        for (auto kind : {tp::HOST_FEATURE_BASELINE, tp::HOST_FEATURE_DETECTABLE})
            for (const char *const *p = tp::get_host_feature_detection(kind); *p; p++)
                if (const tp::FeatureEntry *fe = tp::find_feature(*p))
                    feature_set(&probe_backed, fe->bit);

        tp::ResolveOptions unmasked;
        unmasked.mask_undetectable = false;

        const char *sample = nullptr, *sample_feat = nullptr;
        unsigned affected = 0;

        for (unsigned i = 0; i < tp::num_cpus; i++) {
            const char *name = tp::cpu_table[i].name;

            // The property under test, for every CPU model:
            //
            //   { f in en_features : f is a HW leaf }
            //       is a subset of
            //   entailed_closure(en_features & probe_backed)
            //
            // In words: every hardware feature left enabled is either itself
            // probe-backed, or entailed by a probe-backed feature that also
            // survived masking. HW leaf = is_hw, !is_featureset, !is_privileged;
            // umbrella and privileged bits are excluded because they carry no
            // instructions of their own and are governed by their members.
            //
            // This is strictly stronger than ensuring that the CPU model
            // implies no UNDETECTABLE feature bits, since it also enforces
            // removal for feature bits that have no dedicated runtime probe
            // and which are only indirectly entailed by features not included
            // in the CPU.
            auto masked = tp::resolve_targets_for_llvm(name);
            const tp::FeatureBits &en = masked[0].en_features;
            tp::FeatureBits justified;
            feature_and_out(&justified, &en, &probe_backed);
            _expand_entailed_enable_bits(&justified);

            for (unsigned f = 0; f < tp::num_features; f++) {
                const tp::FeatureEntry &fe = tp::feature_table[f];
                if (!fe.is_hw || fe.is_featureset || fe.is_privileged) continue;
                if (!tp::feature_test(&en, fe.bit)) continue;
                check(tp::feature_test(&justified, fe.bit),
                      (std::string("CPU '") + name + "' enables '" + fe.name +
                       "' with no runtime probe to justify it").c_str());
            }

            auto raw = tp::resolve_targets_for_llvm(name, unmasked);
            tp::FeatureBits dropped;
            feature_andnot(&dropped, &raw[0].en_features, &en);
            if (!feature_any(&dropped)) continue;

            affected++;
            if (sample) continue;
            for (unsigned f = 0; f < tp::num_features; f++) {
                const tp::FeatureEntry &fe = tp::feature_table[f];
                if (!fe.is_hw || fe.is_featureset || fe.is_privileged) continue;
                if (!tp::feature_test(&dropped, fe.bit)) continue;
                sample = name;
                sample_feat = fe.name;
                break;
            }
        }
        printf("  %u/%u CPU models had undetectable defaults masked\n",
               affected, tp::num_cpus);

        // An explicit "+feat" is a deliberate assertion and must outrank the mask.
        if (sample && sample_feat) {
            auto specs = tp::resolve_targets_for_llvm(
                std::string(sample) + ",+" + sample_feat);
            check(tp::has_feature(specs[0].en_features, sample_feat),
                  (std::string("explicit '+") + sample_feat +
                   "' should override the undetectable mask").c_str());
            printf("  override probe: %s,+%s\n", sample, sample_feat);
        }

        // Unlike `resolve_targets_for_llvm()` the cross-platform API (i) does not
        // carry OS information and (ii) is used to match `-march` thresholds for
        // binary artifacts, etc.
        //
        // Since we do not control codegen for `-march` matches (we're comparing
        // features to an external GCC / clang `-march` interpretation) we cannot
        // filter CPU model features by runtime detectability.
#if defined(__x86_64__) || defined(_M_X64)
        const char *host_arch = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
        const char *host_arch = "aarch64";
#elif defined(__riscv) && __riscv_xlen == 64
        const char *host_arch = "riscv64";
#elif defined(__loongarch__) && __loongarch_grlen == 64
        const char *host_arch = "loongarch64";
#else
        const char *host_arch = nullptr;
#endif
        if (sample && sample_feat && host_arch) {
            tp::CrossFeatureBits cfb;
            int bit = tp::cross_feature_bit(host_arch, sample_feat);
            check(tp::cross_lookup_cpu(host_arch, sample, cfb),
                  "cross_lookup_cpu should find the sampled CPU");
            check(bit >= 0, "sampled feature should have a cross-arch bit");
            if (bit >= 0)
                check((cfb.bits[bit / 64] >> (bit % 64)) & 1,
                      (std::string("cross_lookup_cpu('") + sample +
                       "') must still report undetectable '" + sample_feat +
                       "' — it reports table defaults, not runtime-safe features").c_str());
            printf("  cross-query unmasked: %s/%s retains %s\n",
                   host_arch, sample, sample_feat);
        }
    }
    printf("  OK\n");

    // Host-specific sysimage tests — calls tp::find_cpu() and
    // resolve_targets_for_llvm() against the host arch's tables, so
    // they need to be #ifdef'd.
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    {

        check(tp::find_cpu("nonexistent") == nullptr,
              "tp::find_cpu(nonexistent) should return nullptr");

        {
            const tp::FeatureEntry *avx512f = tp::find_feature("avx512f");
            check(avx512f != nullptr, "avx512f should be in the feature table");
            if (avx512f) {
                check(tp::feature_test(&avx512f->implies, tp::find_feature("avx2")->bit),
                      "avx512f should imply avx2");
                check(tp::feature_test(&avx512f->implies, tp::find_feature("fma")->bit),
                      "avx512f should imply fma");
                check(tp::feature_test(&avx512f->implies, tp::find_feature("f16c")->bit),
                      "avx512f should imply f16c");
            }
        }

        {
            auto parsed = tp::parse_target_string(
                "haswell,clone_all;skylake,+avx512f,+avx512bw,-sse4a,opt_size");
            check(parsed.size() == 2, "parser: should parse 2 targets");
            if (parsed.size() == 2) {
                check(parsed[0].flags & tp::TF_CLONE_ALL,
                      "parser: haswell should have clone_all");
                check(parsed[1].flags & tp::TF_OPTSIZE,
                      "parser: skylake should have opt_size");
                check(parsed[1].extra_features.size() == 3,
                      "parser: skylake should have 3 extra features");
                if (parsed[1].extra_features.size() == 3) {
                    check(parsed[1].extra_features[0] == "+avx512f",
                          "parser: first extra should be +avx512f");
                    check(parsed[1].extra_features[1] == "+avx512bw",
                          "parser: second extra should be +avx512bw");
                    check(parsed[1].extra_features[2] == "-sse4a",
                          "parser: third extra should be -sse4a");
                }
            }
        }

        // resolve_targets_for_llvm — explicit CPU names, no host needed.
        {
            auto specs = tp::resolve_targets_for_llvm(
                "generic;haswell;skylake-avx512");

            check(specs.size() == 3, "should produce 3 specs");
            if (specs.size() == 3) {
                check(specs[0].cpu_name == "x86-64", "spec[0] should be x86-64 (normalized)");
                check(specs[0].base == -1, "spec[0] base should be -1");
                check(specs[1].cpu_name == "haswell", "spec[1] should be haswell");
                check(specs[1].base == 0, "spec[1] base should be 0");
                check(tp::has_feature(specs[1].en_features, "fma"),
                      "haswell should have fma vs generic");
                check(!tp::has_feature(specs[1].en_features, "avx512fp16"),
                      "haswell should NOT have avx512fp16");
                check(specs[2].cpu_name == "skylake-avx512", "spec[2] should be skylake-avx512");
                check(tp::has_feature(specs[2].en_features, "avx512f"),
                      "skx should have avx512f");
                check(tp::max_vector_size(specs[2].en_features) == 64,
                      "spec[2] vec_size should be 64 (avx512)");

                check(!tp::has_feature(specs[1].en_features, "rdrnd"),
                      "rdrnd should be stripped from haswell");
                check(!tp::has_feature(specs[1].en_features, "slow-3ops-lea"),
                      "tuning features should not be in en_features");

                tp::FeatureBits combined;
                for (int w = 0; w < TARGET_FEATURE_WORDS; w++)
                    combined.bits[w] = specs[1].en_features.bits[w] | specs[1].dis_features.bits[w];
                check(feature_equal(&combined, &tp::llvm_feature_mask),
                      "en | dis should equal tp::llvm_feature_mask");
            }
        }

        {
            const tp::CPUEntry *gen_cpu = tp::find_cpu("generic");
            const tp::CPUEntry *hsw_cpu = tp::find_cpu("haswell");
            const tp::CPUEntry *skx_cpu = tp::find_cpu("skylake-avx512");
            if (gen_cpu && hsw_cpu && skx_cpu) {
                check(tp::max_vector_size(gen_cpu->features) == 16, "generic should be 16 (SSE)");
                check(tp::max_vector_size(hsw_cpu->features) == 32, "haswell should be 32 (AVX)");
                check(tp::max_vector_size(skx_cpu->features) == 64, "skx should be 64 (AVX-512)");
            }
        }

        // Popular CPU host simulation against Julia's x86_64 CI string.
        // host_features in ResolveOptions only matters for "native" entries —
        // this sysimg string has explicit CPU names, so we skip the opts and
        // use host->features directly for the hand-rolled subset match below.
        printf("\n--- Popular CPU host simulation (x86_64) ---\n");
        auto test_x86_host = [&](const char *host_name, const char *expected_best) {
            const tp::CPUEntry *host = tp::find_cpu(host_name);
            if (!host) { printf("  %s: NOT IN TABLE (skip)\n", host_name); return; }

            auto specs = tp::resolve_targets_for_llvm(
                "generic;sandybridge,-xsaveopt,clone_all;haswell,-rdrnd,base(1);x86-64-v4,-rdrnd,base(1)");

            int best = 0;
            for (int i = (int)specs.size() - 1; i >= 0; i--) {
                tp::FeatureBits target_hw, host_hw, diff;
                tp::feature_and_out(&target_hw, &specs[i].en_features, &tp::llvm_feature_mask);
                tp::feature_and_out(&host_hw, &host->features, &tp::llvm_feature_mask);
                tp::feature_andnot(&diff, &target_hw, &host_hw);
                if (!tp::feature_any(&diff)) { best = i; break; }
            }
            printf("  %s → best match: [%d] %s (expected: %s) %s\n",
                   host_name, best, specs[best].cpu_name.c_str(), expected_best,
                   specs[best].cpu_name == expected_best ? "OK" : "MISMATCH");
            check(specs[best].cpu_name == expected_best,
                  (std::string(host_name) + " should match " + expected_best).c_str());
        };
        test_x86_host("core2", "x86-64");
        test_x86_host("sandybridge", "sandybridge");
        test_x86_host("haswell", "haswell");
        test_x86_host("znver4", "x86-64-v4");
        test_x86_host("skylake-avx512", "x86-64-v4");

        // psABI-level sysimg targets (x86-64-v2/v3/v4 instead of named CPUs)
        printf("\n--- psABI level targets (x86_64) ---\n");
        auto test_x86_psabi = [&](const char *host_name, const char *expected_best) {
            const tp::CPUEntry *host = tp::find_cpu(host_name);
            if (!host) { printf("  %s: NOT IN TABLE (skip)\n", host_name); return; }

            auto specs = tp::resolve_targets_for_llvm(
                "generic;x86-64-v2,clone_all;x86-64-v3,-rdrnd,base(1);x86-64-v4,-rdrnd,base(1)");

            int best = 0;
            for (int i = (int)specs.size() - 1; i >= 0; i--) {
                tp::FeatureBits target_hw, host_hw, diff;
                tp::feature_and_out(&target_hw, &specs[i].en_features, &tp::llvm_feature_mask);
                tp::feature_and_out(&host_hw, &host->features, &tp::llvm_feature_mask);
                tp::feature_andnot(&diff, &target_hw, &host_hw);
                if (!tp::feature_any(&diff)) { best = i; break; }
            }
            printf("  %s → [%d] %s (expected: %s) %s\n",
                   host_name, best, specs[best].cpu_name.c_str(), expected_best,
                   specs[best].cpu_name == expected_best ? "OK" : "MISMATCH");
            check(specs[best].cpu_name == expected_best,
                  (std::string(host_name) + " psABI should match " + expected_best).c_str());
        };
        test_x86_psabi("core2", "x86-64");
        test_x86_psabi("haswell", "x86-64-v3");
        test_x86_psabi("znver1", "x86-64-v3");
        test_x86_psabi("znver4", "x86-64-v4");
        test_x86_psabi("skylake-avx512", "x86-64-v4");

        // Serialization round-trip — explicit CPU names, no host needed.
        printf("\n--- Serialization round-trip (x86_64) ---\n");
        {
            auto specs = tp::resolve_targets_for_llvm(
                "generic;x86-64-v2,clone_all;x86-64-v3,-rdrnd,base(1);x86-64-v4,-rdrnd,base(1)");

            auto blob = tp::serialize_targets(specs);
            check(blob.size() > 0, "serialized data should be non-empty");

            auto restored = tp::deserialize_targets(blob.data(), blob.size()).value_or(std::vector<tp::LLVMTargetSpec>{});
            check(restored.size() == specs.size(), "round-trip: same count");
            for (size_t i = 0; i < specs.size() && i < restored.size(); i++) {
                check(restored[i].cpu_name == specs[i].cpu_name,
                      ("round-trip name mismatch at " + std::to_string(i)).c_str());
                check(restored[i].flags == specs[i].flags,
                      ("round-trip flags mismatch at " + std::to_string(i)).c_str());
                check(restored[i].base == specs[i].base,
                      ("round-trip base mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].en_features, &specs[i].en_features),
                      ("round-trip en_features mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].dis_features, &specs[i].dis_features),
                      ("round-trip dis_features mismatch at " + std::to_string(i)).c_str());
            }
            printf("  OK (%zu bytes, %zu targets)\n", blob.size(), specs.size());
        }

        // Target matching via library API ("native" — needs host_opts)
        printf("\n--- Target matching (x86_64) ---\n");
        auto test_match = [&](const char *host_name, const char *target_str,
                              const char *expected_best) {
            const tp::CPUEntry *host = tp::find_cpu(host_name);
            if (!host) { printf("  %s: NOT IN TABLE (skip)\n", host_name); return; }

            auto sysimg_specs = tp::resolve_targets_for_llvm(target_str);

            tp::ResolveOptions host_opts;
            host_opts.host_features = &host->features;
            host_opts.host_cpu = host_name;
            auto host_specs = tp::resolve_targets_for_llvm("native", host_opts);
            check(!host_specs.empty(), "host should produce at least 1 spec");

            auto match = tp::match_targets(sysimg_specs, host_specs[0]);

            const char *matched = match.best_idx >= 0
                ? sysimg_specs[match.best_idx].cpu_name.c_str() : "NONE";
            printf("  %s → [%d] %s (expected: %s) %s\n",
                   host_name, match.best_idx, matched, expected_best,
                   std::string(matched) == expected_best ? "OK" : "MISMATCH");
            check(std::string(matched) == expected_best,
                  (std::string(host_name) + " match should be " + expected_best).c_str());
        };
        test_match("core2", "generic;x86-64-v2,clone_all;x86-64-v3,base(1);x86-64-v4,base(1)", "x86-64");
        test_match("haswell", "generic;x86-64-v2,clone_all;x86-64-v3,base(1);x86-64-v4,base(1)", "x86-64-v3");
        test_match("znver4", "generic;x86-64-v2,clone_all;x86-64-v3,base(1);x86-64-v4,base(1)", "x86-64-v4");

        // Regression: a host with cpu_name == "generic" but rich features
        // (e.g. an unrecognized Intel model that fell through detection but
        // still has AVX2 via CPUID) must rank by features and pick the
        // feature-richest compatible shard, not lock onto the generic shard.
        // See JuliaLang/julia#61626.
        printf("\n--- match_targets: feature-richest compatible shard wins ---\n");
        {
            const tp::CPUEntry *haswell = tp::find_cpu("haswell");
            check(haswell != nullptr, "haswell should be in the table");
            if (haswell) {
                auto sysimg_specs = tp::resolve_targets_for_llvm(
                    "generic;sandybridge,-xsaveopt,clone_all;haswell,-rdrnd,base(1)");
                check(sysimg_specs.size() == 3, "release-like sysimage should parse to 3 specs");

                // Synthesize a host: name "generic", features = haswell's.
                tp::LLVMTargetSpec host{};
                host.cpu_name = "generic";
                host.en_features = haswell->features;
                // dis_features must NOT include anything haswell enables, or the
                // matcher will reject haswell as incompatible.
                for (unsigned i = 0; i < TARGET_FEATURE_WORDS; i++)
                    host.dis_features.bits[i] = ~haswell->features.bits[i];

                auto match = tp::match_targets(sysimg_specs, host);
                check(match.best_idx == 2,
                      ("generic-named host with haswell features should pick haswell shard "
                       "(got idx=" + std::to_string(match.best_idx) + ")").c_str());
            }
        }
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    {
        const tp::CPUEntry *a57_cpu = tp::find_cpu("cortex-a57");
        const tp::CPUEntry *a78_cpu = tp::find_cpu("cortex-a78");

        check(tp::find_cpu("nonexistent") == nullptr,
              "tp::find_cpu(nonexistent) should return nullptr");

        {
            const tp::FeatureEntry *sve2 = tp::find_feature("sve2");
            check(sve2 != nullptr, "sve2 should be in the feature table");
            if (sve2) {
                check(tp::feature_test(&sve2->implies, tp::find_feature("sve")->bit),
                      "sve2 should imply sve");
            }
            const tp::FeatureEntry *v82a = tp::find_feature("v8.2a");
            check(v82a != nullptr, "v8.2a should be in the feature table");
            if (v82a) {
                check(tp::feature_test(&v82a->implies, tp::find_feature("v8.1a")->bit),
                      "v8.2a should imply v8.1a");
            }
        }

        printf("\n--- Feature string should include 'arch' feature bits ---\n");
        {
            const tp::CPUEntry *host_entry = tp::find_cpu(host_cpu.c_str());
            tp::FeatureBits table_uarch{}, detected_uarch{};
            if (host_entry)
                tp::feature_and_out(&table_uarch, &host_entry->features, &tp::uarch_feature_mask);
            tp::feature_and_out(&detected_uarch, &host_feats, &tp::uarch_feature_mask);

            if (!host_entry || !tp::feature_any(&table_uarch)) {
                printf("  %s has no uarch bits in its table entry (skip)\n",
                       host_cpu.c_str());
            } else {
                bool any = tp::feature_any(&detected_uarch);
                check(any, "host CPU should have at least one detected uarch flag");
                if (!any) {
                    for (unsigned i = 0; i < tp::num_features; i++)
                        if (tp::feature_test(&table_uarch, tp::feature_table[i].bit))
                            printf("    expected (from table): %s\n", tp::feature_table[i].name);
                } else {
                    printf("  OK\n");
                }
            }
        }

        {
            auto parsed = tp::parse_target_string(
                "cortex-a57,clone_all;cortex-a78,+sve2,-aes,opt_size");
            check(parsed.size() == 2, "parser: should parse 2 targets");
            if (parsed.size() == 2) {
                check(parsed[0].flags & tp::TF_CLONE_ALL,
                      "parser: cortex-a57 should have clone_all");
                check(parsed[1].flags & tp::TF_OPTSIZE,
                      "parser: cortex-a78 should have opt_size");
                check(parsed[1].extra_features.size() == 2,
                      "parser: cortex-a78 should have 2 extra features");
                if (parsed[1].extra_features.size() == 2) {
                    check(parsed[1].extra_features[0] == "+sve2",
                          "parser: first extra should be +sve2");
                    check(parsed[1].extra_features[1] == "-aes",
                          "parser: second extra should be -aes");
                }
            }
        }

        // resolve_targets_for_llvm — explicit CPU names only.
        {
            auto specs = tp::resolve_targets_for_llvm(
                "generic;cortex-a57;cortex-a78");

            check(specs.size() == 3, "should produce 3 specs");
            if (specs.size() == 3) {
                check(specs[0].cpu_name == "generic", "spec[0] should be generic");
                check(specs[0].base == -1, "spec[0] base should be -1");
                check(specs[1].cpu_name == "cortex-a57", "spec[1] should be cortex-a57");
                check(specs[1].base == 0, "spec[1] base should be 0");
                check(specs[2].cpu_name == "cortex-a78", "spec[2] should be cortex-a78");
                check(specs[2].base == 0, "spec[2] base should be 0");
                // a78 is ARMv8.2, a57 is ARMv8.0 → must introduce new ISA bits
                check(tp::has_feature(specs[2].en_features, "fullfp16") &&
                      !tp::has_feature(specs[1].en_features, "fullfp16"),
                      "a78 should add new ISA features vs a57");

                tp::FeatureBits combined;
                for (int w = 0; w < TARGET_FEATURE_WORDS; w++)
                    combined.bits[w] = specs[1].en_features.bits[w] | specs[1].dis_features.bits[w];
                check(feature_equal(&combined, &tp::llvm_feature_mask),
                      "en | dis should equal tp::llvm_feature_mask");
            }
        }

        // Popular CPU host simulation against Julia's aarch64 Linux CI string
        printf("\n--- Popular CPU host simulation (aarch64) ---\n");
        const char *aarch64_ci =
            "generic;cortex-a57;thunderx2t99;carmel,clone_all;apple-m1,base(3);neoverse-512tvb,base(3)";
        auto test_a64_host = [&](const char *host_name, const char *expected_best) {
            const tp::CPUEntry *host = tp::find_cpu(host_name);
            if (!host) { printf("  %s: NOT IN TABLE (skip)\n", host_name); return; }

            auto specs = tp::resolve_targets_for_llvm(aarch64_ci);

            int best = 0;
            for (int i = (int)specs.size() - 1; i >= 0; i--) {
                tp::FeatureBits target_hw, host_hw, diff;
                tp::feature_and_out(&target_hw, &specs[i].en_features, &tp::llvm_feature_mask);
                tp::feature_and_out(&host_hw, &host->features, &tp::llvm_feature_mask);
                tp::feature_andnot(&diff, &target_hw, &host_hw);
                if (!tp::feature_any(&diff)) { best = i; break; }
            }
            printf("  %s → best match: [%d] %s (expected: %s) %s\n",
                   host_name, best, specs[best].cpu_name.c_str(), expected_best,
                   specs[best].cpu_name == expected_best ? "OK" : "MISMATCH");
            check(specs[best].cpu_name == expected_best,
                  (std::string(host_name) + " should match " + expected_best).c_str());
        };
        test_a64_host("cortex-a57", "cortex-a57");
        test_a64_host("apple-m1", "apple-m1");

        // Serialization round-trip — explicit CPU names, no host needed.
        printf("\n--- Serialization round-trip (aarch64) ---\n");
        {
            auto specs = tp::resolve_targets_for_llvm(
                "generic;cortex-a57;cortex-a78,clone_all");

            auto blob = tp::serialize_targets(specs);
            check(blob.size() > 0, "serialized data should be non-empty");

            auto restored = tp::deserialize_targets(blob.data(), blob.size()).value_or(std::vector<tp::LLVMTargetSpec>{});
            check(restored.size() == specs.size(), "round-trip: same count");
            for (size_t i = 0; i < specs.size() && i < restored.size(); i++) {
                check(restored[i].cpu_name == specs[i].cpu_name,
                      ("round-trip name mismatch at " + std::to_string(i)).c_str());
                check(restored[i].flags == specs[i].flags,
                      ("round-trip flags mismatch at " + std::to_string(i)).c_str());
                check(restored[i].base == specs[i].base,
                      ("round-trip base mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].en_features, &specs[i].en_features),
                      ("round-trip en_features mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].dis_features, &specs[i].dis_features),
                      ("round-trip dis_features mismatch at " + std::to_string(i)).c_str());
            }
            printf("  OK (%zu bytes, %zu targets)\n", blob.size(), specs.size());
        }

        // Target matching via library API ("native" — needs host_opts)
        printf("\n--- Target matching (aarch64) ---\n");
        auto test_match = [&](const char *host_name, const char *target_str,
                              const char *expected_best) {
            const tp::CPUEntry *host = tp::find_cpu(host_name);
            if (!host) { printf("  %s: NOT IN TABLE (skip)\n", host_name); return; }

            auto sysimg_specs = tp::resolve_targets_for_llvm(target_str);

            tp::ResolveOptions host_opts;
            host_opts.host_features = &host->features;
            host_opts.host_cpu = host_name;
            auto host_specs = tp::resolve_targets_for_llvm("native", host_opts);
            check(!host_specs.empty(), "host should produce at least 1 spec");

            auto match = tp::match_targets(sysimg_specs, host_specs[0]);

            const char *matched = match.best_idx >= 0
                ? sysimg_specs[match.best_idx].cpu_name.c_str() : "NONE";
            printf("  %s → [%d] %s (expected: %s) %s\n",
                   host_name, match.best_idx, matched, expected_best,
                   std::string(matched) == expected_best ? "OK" : "MISMATCH");
            check(std::string(matched) == expected_best,
                  (std::string(host_name) + " match should be " + expected_best).c_str());
        };
        test_match("cortex-a57", aarch64_ci, "cortex-a57");
        test_match("apple-m1", aarch64_ci, "apple-m1");
    }
#elif defined(__riscv) && __riscv_xlen == 64
    {
        // sifive-u74 is the most widely-deployed RISC-V CPU in the LLVM
        // tables (RVA20-class). Used as both a fixture and a sample host.
        const tp::CPUEntry *u74_cpu = tp::find_cpu("sifive-u74");

        check(tp::find_cpu("nonexistent") == nullptr,
              "tp::find_cpu(nonexistent) should return nullptr");
        check(u74_cpu != nullptr, "tp::find_cpu(sifive-u74) should be in the table");

        // Parser coverage: clone_all, +/-feature, opt_size
        {
            auto parsed = tp::parse_target_string(
                "sifive-u74,clone_all;sifive-u74,+m,-c,opt_size");
            check(parsed.size() == 2, "parser: should parse 2 targets");
            if (parsed.size() == 2) {
                check(parsed[0].flags & tp::TF_CLONE_ALL,
                      "parser: first should have clone_all");
                check(parsed[1].flags & tp::TF_OPTSIZE,
                      "parser: second should have opt_size");
                check(parsed[1].extra_features.size() == 2,
                      "parser: second should have 2 extra features");
            }
        }

        // resolve_targets_for_llvm — explicit CPU names, no host needed.
        {
            auto documented = tp::resolve_targets_for_llvm(
                "generic-rv64,i,m,a,f,d,zicsr,zifencei,c");
            check(documented.size() == 1, "documented RISC-V target should produce 1 spec");
            if (documented.size() == 1)
                check(tp::has_feature(documented[0].en_features, "d"),
                      "documented RISC-V target should enable d");

            auto specs = tp::resolve_targets_for_llvm(
                "sifive-u74;sifive-u74,clone_all");
            check(specs.size() == 2, "should produce 2 specs");
            if (specs.size() == 2) {
                tp::FeatureBits combined;
                for (int w = 0; w < TARGET_FEATURE_WORDS; w++)
                    combined.bits[w] = specs[1].en_features.bits[w] | specs[1].dis_features.bits[w];
                check(feature_equal(&combined, &tp::llvm_feature_mask),
                      "en | dis should equal tp::llvm_feature_mask");
            }
        }

        // Serialization round-trip
        printf("\n--- Serialization round-trip (riscv64) ---\n");
        {
            auto specs = tp::resolve_targets_for_llvm("sifive-u74;sifive-u74,clone_all");
            auto blob = tp::serialize_targets(specs);
            check(blob.size() > 0, "serialized data should be non-empty");

            auto restored = tp::deserialize_targets(blob.data(), blob.size()).value_or(std::vector<tp::LLVMTargetSpec>{});
            check(restored.size() == specs.size(), "round-trip: same count");
            for (size_t i = 0; i < specs.size() && i < restored.size(); i++) {
                check(restored[i].cpu_name == specs[i].cpu_name,
                      ("round-trip name mismatch at " + std::to_string(i)).c_str());
                check(restored[i].flags == specs[i].flags,
                      ("round-trip flags mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].en_features, &specs[i].en_features),
                      ("round-trip en_features mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].dis_features, &specs[i].dis_features),
                      ("round-trip dis_features mismatch at " + std::to_string(i)).c_str());
            }
            printf("  OK (%zu bytes, %zu targets)\n", blob.size(), specs.size());
        }

        // Target matching via library API ("native" — needs host_opts).
        printf("\n--- Target matching (riscv64) ---\n");
        if (u74_cpu) {
            auto sysimg_specs = tp::resolve_targets_for_llvm("sifive-u74");

            tp::ResolveOptions host_opts;
            host_opts.host_features = &u74_cpu->features;
            host_opts.host_cpu = "sifive-u74";
            auto host_specs = tp::resolve_targets_for_llvm("native", host_opts);
            check(!host_specs.empty(), "host should produce at least 1 spec");

            if (!host_specs.empty()) {
                auto match = tp::match_targets(sysimg_specs, host_specs[0]);
                const char *matched = match.best_idx >= 0
                    ? sysimg_specs[match.best_idx].cpu_name.c_str() : "NONE";
                printf("  sifive-u74 → [%d] %s\n", match.best_idx, matched);
                check(match.best_idx >= 0,
                      "sifive-u74 host should match its own sysimg target");
            }
        }
    }
#elif defined(__loongarch__) && __loongarch_grlen == 64
    {
        // generic-la64 is the baseline CPU for LoongArch64 in LLVM.
        // Used as both a fixture and a sample host.
        const tp::CPUEntry *generic_cpu = tp::find_cpu("generic-la64");

        check(tp::find_cpu("nonexistent") == nullptr,
              "tp::find_cpu(nonexistent) should return nullptr");
        check(generic_cpu != nullptr, "tp::find_cpu(generic-la64) should be in the table");

        // Parser coverage: clone_all, +/-feature, opt_size
        {
            auto parsed = tp::parse_target_string(
                "generic-la64,clone_all;generic-la64,+f,-d,opt_size");
            check(parsed.size() == 2, "parser: should parse 2 targets");
            if (parsed.size() == 2) {
                check(parsed[0].flags & tp::TF_CLONE_ALL,
                      "parser: first should have clone_all");
                check(parsed[1].flags & tp::TF_OPTSIZE,
                      "parser: second should have opt_size");
                check(parsed[1].extra_features.size() == 2,
                      "parser: second should have 2 extra features");
            }
        }

        // resolve_targets_for_llvm — explicit CPU names, no host needed.
        {
            auto specs = tp::resolve_targets_for_llvm("generic-la64;generic-la64,clone_all");
            check(specs.size() == 2, "should produce 2 specs");
            if (specs.size() == 2) {
                tp::FeatureBits combined;
                for (int w = 0; w < TARGET_FEATURE_WORDS; w++)
                    combined.bits[w] = specs[1].en_features.bits[w] | specs[1].dis_features.bits[w];
                check(feature_equal(&combined, &tp::llvm_feature_mask),
                      "en | dis should equal tp::llvm_feature_mask");
            }
        }

        // Serialization round-trip
        printf("\n--- Serialization round-trip (loongarch64) ---\n");
        {
            auto specs = tp::resolve_targets_for_llvm("generic-la64;generic-la64,clone_all");
            auto blob = tp::serialize_targets(specs);
            check(blob.size() > 0, "serialized data should be non-empty");

            auto restored = tp::deserialize_targets(blob.data(), blob.size()).value_or(std::vector<tp::LLVMTargetSpec>{});
            check(restored.size() == specs.size(), "round-trip: same count");
            for (size_t i = 0; i < specs.size() && i < restored.size(); i++) {
                check(restored[i].cpu_name == specs[i].cpu_name,
                      ("round-trip name mismatch at " + std::to_string(i)).c_str());
                check(restored[i].flags == specs[i].flags,
                      ("round-trip flags mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].en_features, &specs[i].en_features),
                      ("round-trip en_features mismatch at " + std::to_string(i)).c_str());
                check(feature_equal(&restored[i].dis_features, &specs[i].dis_features),
                      ("round-trip dis_features mismatch at " + std::to_string(i)).c_str());
            }
            printf("  OK (%zu bytes, %zu targets)\n", blob.size(), specs.size());
        }

        // Vector register widths (in bytes)
        {
            const tp::CPUEntry *base_la64 = tp::find_cpu("loongarch64");
            const tp::CPUEntry *la464_cpu = tp::find_cpu("la464");
            const tp::CPUEntry *la664_cpu = tp::find_cpu("la664");
            check(base_la64 != nullptr, "tp::find_cpu(loongarch64) should be in the table");
            check(la464_cpu != nullptr, "tp::find_cpu(la464) should be in the table");
            check(la664_cpu != nullptr, "tp::find_cpu(la664) should be in the table");
            if (base_la64)
                check(tp::max_vector_size(base_la64->features) == 0,
                      "loongarch64 (no LSX) max_vector_size should be 0 bytes");
            if (generic_cpu)
                check(tp::max_vector_size(generic_cpu->features) == 16,
                      "generic-la64 (LSX) max_vector_size should be 16 bytes");
            if (la464_cpu)
                check(tp::max_vector_size(la464_cpu->features) == 32,
                      "la464 (LASX) max_vector_size should be 32 bytes");
            if (la664_cpu)
                check(tp::max_vector_size(la664_cpu->features) == 32,
                      "la664 (LASX) max_vector_size should be 32 bytes");
        }

        // Target matching via library API ("native" — needs host_opts).
        printf("\n--- Target matching (loongarch64) ---\n");
        {
            auto sysimg_specs = tp::resolve_targets_for_llvm("generic-la64;la464,clone_all;la664,base(1)");
            check(sysimg_specs.size() == 3, "should resolve 3 loongarch64 sysimg targets");

            const tp::CPUEntry *la464_cpu = tp::find_cpu("la464");
            const tp::CPUEntry *la664_cpu = tp::find_cpu("la664");
            struct HostCase {
                const char *name;
                const tp::CPUEntry *cpu;
                int expected_idx;
                int expected_vreg;
            } cases[] = {
                { "generic-la64", generic_cpu, 0, 16 },
                { "la464",        la464_cpu,   1, 32 },
                { "la664",        la664_cpu,   2, 32 },
            };
            for (const auto &hc : cases) {
                if (!hc.cpu) continue;
                tp::ResolveOptions host_opts;
                host_opts.host_features = &hc.cpu->features;
                host_opts.host_cpu = hc.name;
                auto host_specs = tp::resolve_targets_for_llvm("native", host_opts);
                check(!host_specs.empty(), "host should produce at least 1 spec");
                if (!host_specs.empty()) {
                    auto match = tp::match_targets(sysimg_specs, host_specs[0]);
                    const char *matched = match.best_idx >= 0
                        ? sysimg_specs[match.best_idx].cpu_name.c_str() : "NONE";
                    printf("  %s → [%d] %s (vreg=%d)\n", hc.name, match.best_idx, matched, match.vreg_size);
                    check(match.best_idx == hc.expected_idx,
                          (std::string(hc.name) + " host should match expected sysimg target").c_str());
                    check(match.vreg_size == hc.expected_vreg,
                          (std::string(hc.name) + " match should report expected vreg_size in bytes").c_str());
                }
            }
        }
    }
#else
    printf("\n--- Host-specific sysimage tests: SKIPPED (unknown host arch) ---\n");
#endif

    // === 3. Cross-arch queries ===
    printf("\n--- Cross-arch queries ---\n");
    {
        const char *arches[] = {"x86_64", "aarch64", "riscv64", "loongarch64"};
        for (const char *arch : arches) {
            unsigned nf = tp::cross_num_features(arch);
            unsigned nc = tp::cross_num_cpus(arch);
            unsigned nw = tp::cross_feature_words(arch);
            printf("  %s: %u features, %u CPUs, %u words\n", arch, nf, nc, nw);
            check(nc > 5, "should have >5 CPUs");
            if (std::string(arch) != "loongarch64") {
                check(nf > 50, "should have >50 features");
            } else {
                check(nf > 10, "loongarch64 should have >10 features");
            }
            // Derive rather than hardcode, so regenerated tables that add
            // features don't need this bound edited every time.
            check(nw == (nf + 63) / 64, "words should cover the feature count");
            check(nw <= tp::MAX_FEATURE_WORDS,
                  "words must fit in CrossFeatureBits");
        }
        check(tp::cross_num_features("arm64") == tp::cross_num_features("aarch64"),
              "arm64 should normalize to aarch64");

        tp::CrossFeatureBits fb;
        check(tp::cross_lookup_cpu("x86_64", "haswell", fb),     "haswell should be found");
        check(tp::cross_lookup_cpu("aarch64", "cortex-a78", fb), "cortex-a78 should be found");
        check(tp::cross_lookup_cpu("riscv64", "sifive-u74", fb), "sifive-u74 should be found");
        check(tp::cross_lookup_cpu("loongarch64", "generic-la64", fb), "generic-la64 should be found");
        check(!tp::cross_lookup_cpu("x86_64", "nonexistent", fb), "nonexistent should not be found");

        auto has_cross = [&](const char *arch, const char *cpu, const char *feat) {
            tp::CrossFeatureBits cfb;
            if (!tp::cross_lookup_cpu(arch, cpu, cfb)) return false;
            int bit = tp::cross_feature_bit(arch, feat);
            if (bit < 0) return false;
            return ((cfb.bits[bit / 64] >> (bit % 64)) & 1) != 0;
        };
        check(has_cross("x86_64",  "haswell",     "avx2"), "haswell should have avx2");
        check(has_cross("aarch64", "cortex-x925", "sve2"), "cortex-x925 should have sve2");
        check(has_cross("riscv64", "sifive-u74",  "m"),    "sifive-u74 should have m (multiply)");
        check(has_cross("loongarch64", "generic-la64", "f"),    "generic-la64 should have f (single-precision FP)");
        // LoongArch64 cross-lookup must expose user-space v1.1 atomics/features on la664,
        // keep them absent on la464, and suppress privileged lvz on both.
        check( has_cross("loongarch64", "la664", "lam-bh"),     "la664 should have lam-bh");
        check( has_cross("loongarch64", "la664", "lamcas"),     "la664 should have lamcas");
        check( has_cross("loongarch64", "la664", "scq"),        "la664 should have scq");
        check( has_cross("loongarch64", "la664", "frecipe"),    "la664 should have frecipe");
        check( has_cross("loongarch64", "la664", "div32"),      "la664 should have div32");
        check( has_cross("loongarch64", "la664", "ld-seq-sa"),  "la664 should have ld-seq-sa");
        check(!has_cross("loongarch64", "la664", "lvz"),        "la664 cross-lookup should suppress privileged lvz");
        check( has_cross("loongarch64", "la464", "lasx"),       "la464 should have lasx");
        check(!has_cross("loongarch64", "la464", "div32"),      "la464 should not have div32");
        check(!has_cross("loongarch64", "la464", "ld-seq-sa"),  "la464 should not have ld-seq-sa");
        check(!has_cross("loongarch64", "la464", "lam-bh"),     "la464 should not have lam-bh");
        check(!has_cross("loongarch64", "la464", "lamcas"),     "la464 should not have lamcas");
        check(!has_cross("loongarch64", "la464", "lvz"),        "la464 cross-lookup should suppress privileged lvz");

        // AArch64 cross-lookup must surface uarch bits (v8.x / v9.x) and
        // suppress privileged HW bits (EL2/EL3, user-space can't probe).
        check( has_cross("aarch64", "cortex-x925", "v8.1a"),
               "cortex-x925 cross-lookup should include uarch bit v8.1a");
        check( has_cross("aarch64", "cortex-x925", "v9a"),
               "cortex-x925 cross-lookup should include uarch bit v9a");
        check(!has_cross("aarch64", "cortex-x925", "el2vmsa"),
              "cortex-x925 cross-lookup should not include privileged bit el2vmsa");
        check(!has_cross("aarch64", "cortex-x925", "el3"),
              "cortex-x925 cross-lookup should not include privileged bit el3");
        check(!has_cross("aarch64", "cortex-x925", "ccidx"),
              "cortex-x925 cross-lookup should not include privileged bit ccidx");

        unsigned ver = tp::cross_tables_version_major("x86_64");
        printf("  tables version: %u\n", ver);
        check(ver >= 18, "tables version should be >= 18");
        check(tp::cross_tables_version_major("aarch64") == ver,
              "all arches should report the same tables version");
        check(tp::cross_tables_version_major("riscv64") == ver,
              "riscv64 should report the same tables version");
        check(tp::cross_tables_version_major("loongarch64") == ver,
              "loongarch64 should report the same tables version");
    }

    if (failures > 0) {
        printf("\nFAILED: %d test(s) failed.\n", failures);
        return 1;
    }
    printf("\nDone. All tests passed.\n");
    return 0;
}
