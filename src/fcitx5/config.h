#ifndef WETYPE_FCITX5_CONFIG_H
#define WETYPE_FCITX5_CONFIG_H

#include <fcitx-config/configuration.h>
#include <fcitx-utils/i18n.h>

namespace wetype_fcitx5 {

/*
 * S11：fcitx5 原生配置页里的微信输入法选项。
 *
 * 字段顺序就是配置页上的显示顺序；Option 的路径名会持久化到
 * ~/.config/fcitx5/conf/wetype.conf，由 fcitx5 自己读写。插件在启动和
 * setConfig() 时把这些值用 config_set 推给宿主（见 engine.cpp）。
 *
 * 模糊音只有 9 个开放项；引擎会话 config 里其余 10 个模糊音位保持 0。
 */
FCITX_CONFIGURATION(
    WetypeConfig,
    fcitx::Option<bool> fuzzyZhZ{this, "FuzzyZhZ", _("zh 与 z 不分"), false};
    fcitx::Option<bool> fuzzyChC{this, "FuzzyChC", _("ch 与 c 不分"), false};
    fcitx::Option<bool> fuzzyShS{this, "FuzzyShS", _("sh 与 s 不分"), false};
    fcitx::Option<bool> fuzzyNL{this, "FuzzyNL", _("n 与 l 不分"), false};
    fcitx::Option<bool> fuzzyAnAng{this, "FuzzyAnAng", _("an 与 ang 不分"),
                                   false};
    fcitx::Option<bool> fuzzyEnEng{this, "FuzzyEnEng", _("en 与 eng 不分"),
                                   false};
    fcitx::Option<bool> fuzzyInIng{this, "FuzzyInIng", _("in 与 ing 不分"),
                                   false};
    fcitx::Option<bool> fuzzyHuiFei{this, "FuzzyHuiFei", _("hui 与 fei 不分"),
                                    false};
    fcitx::Option<bool> fuzzyHuangWang{
        this, "FuzzyHuangWang", _("huang 与 wang 不分"), false};
    fcitx::Option<int, fcitx::IntConstrain> candidatePageSize{
        this, "CandidatePageSize", _("候选个数"), 5,
        fcitx::IntConstrain(3, 9)};
    fcitx::Option<bool> phrasesEnabled{this, "Phrases", _("启用常用语"), true};
    fcitx::Option<bool> clipboardEnabled{this, "Clipboard",
                                         _("记录剪贴板历史"), true};
);

} // namespace wetype_fcitx5

#endif /* WETYPE_FCITX5_CONFIG_H */
