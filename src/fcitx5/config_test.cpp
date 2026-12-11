/*
 * S11 配置类单元测试（make test-config → build/tests/test-config）。
 *
 * 只链接 Fcitx5Config：WetypeConfig 是 fcitx5 的标准配置对象，测试验证
 *   1) 默认值；
 *   2) 改值后经 RawConfig 序列化/反序列化往返一致（fcitx5 配置页落盘走
 *      的就是这条路径）；
 *   3) 未知键被忽略、越界值被拒绝且不崩溃。
 * 退出码 0 表示全部通过。
 */

#include "fcitx5/config.h"

#include <fcitx-config/rawconfig.h>

#include <cstdio>

namespace {

int g_failures = 0;

void check(bool condition, const char *what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

bool allFuzzyOff(const wetype_fcitx5::WetypeConfig &config)
{
    return !config.fuzzyZhZ.value() && !config.fuzzyChC.value()
           && !config.fuzzyShS.value() && !config.fuzzyNL.value()
           && !config.fuzzyAnAng.value() && !config.fuzzyEnEng.value()
           && !config.fuzzyInIng.value() && !config.fuzzyHuiFei.value()
           && !config.fuzzyHuangWang.value();
}

void testDefaults()
{
    wetype_fcitx5::WetypeConfig config;

    check(allFuzzyOff(config), "默认模糊音应全部关闭");
    check(config.candidatePageSize.value() == 5, "默认候选个数应为 5");
    check(config.phrasesEnabled.value(), "默认应启用常用语");
    check(config.clipboardEnabled.value(), "默认应记录剪贴板历史");
    std::printf("ok   默认值\n");
}

void testRoundTrip()
{
    wetype_fcitx5::WetypeConfig original;

    check(original.fuzzyZhZ.setValue(true), "fuzzyZhZ 应可设为 true");
    check(original.fuzzyAnAng.setValue(true), "fuzzyAnAng 应可设为 true");
    check(original.fuzzyEnEng.setValue(true), "fuzzyEnEng 应可设为 true");
    check(original.candidatePageSize.setValue(7), "候选个数应可设为 7");
    check(original.phrasesEnabled.setValue(false), "常用语应可关闭");
    check(original.clipboardEnabled.setValue(false), "剪贴板应可关闭");

    fcitx::RawConfig raw;
    original.save(raw);

    wetype_fcitx5::WetypeConfig restored;
    restored.load(raw, true);
    check(restored == original, "RawConfig 往返后配置应完全一致");
    check(restored.fuzzyZhZ.value(), "往返后 fuzzyZhZ 应为 true");
    check(restored.fuzzyAnAng.value(), "往返后 fuzzyAnAng 应为 true");
    check(restored.fuzzyEnEng.value(), "往返后 fuzzyEnEng 应为 true");
    check(!restored.fuzzyChC.value(), "往返后 fuzzyChC 应仍为 false");
    check(restored.candidatePageSize.value() == 7, "往返后候选个数应为 7");
    check(!restored.phrasesEnabled.value(), "往返后常用语应为关闭");
    check(!restored.clipboardEnabled.value(), "往返后剪贴板应为关闭");

    /* 再存一次，RawConfig 也必须与第一次完全一致（配置页重复保存）。 */
    fcitx::RawConfig again;
    restored.save(again);
    check(again == raw, "二次序列化结果应与第一次一致");
    std::printf("ok   RawConfig 往返\n");
}

void testUnknownKeys()
{
    fcitx::RawConfig raw;

    raw["FuzzyZhZ"] = "True";
    raw["CandidatePageSize"] = "9";
    raw["DefinitelyUnknown"] = "42";
    raw["AnotherUnknown"] = "whatever";
    raw["Nested"]["a"] = "b";

    wetype_fcitx5::WetypeConfig config;
    config.load(raw, true);
    check(config.fuzzyZhZ.value(), "已知键应与未知键共存并生效");
    check(config.candidatePageSize.value() == 9, "已知 int 键应生效");
    check(!config.fuzzyChC.value(), "未出现的已知键应保持默认值");
    check(config.phrasesEnabled.value(), "未知键不应改变常用语默认值");
    std::printf("ok   未知键被忽略\n");

    /* 越界值：IntConstrain(3, 9) 拒绝 42，值保持不变且不崩溃。 */
    fcitx::RawConfig outOfRange;
    outOfRange["CandidatePageSize"] = "42";
    wetype_fcitx5::WetypeConfig bounded;
    bounded.load(outOfRange, true);
    check(bounded.candidatePageSize.value() == 5,
          "越界候选个数应被拒绝并保持默认值");
    std::printf("ok   越界值被拒绝\n");
}

} // namespace

int main()
{
    testDefaults();
    testRoundTrip();
    testUnknownKeys();
    if (g_failures != 0) {
        std::fprintf(stderr, "test-config: %d 项失败\n", g_failures);
        return 1;
    }
    std::printf("test-config: OK\n");
    return 0;
}
