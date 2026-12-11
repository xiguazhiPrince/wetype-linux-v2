#ifndef WETYPE_FCITX5_ENGINE_H
#define WETYPE_FCITX5_ENGINE_H

#include <fcitx/addoninstance.h>
#include <fcitx/candidatelist.h>
#include <fcitx/inputcontextproperty.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/instance.h>

#include <memory>
#include <string>
#include <vector>

#include "client/client.h"
#include "fcitx5/config.h"

namespace wetype_fcitx5 {

struct SessionState : public fcitx::InputContextProperty {
    SessionState() = default;
    ~SessionState() override;

    wclient *client = nullptr;
    uint64_t session = 0;
    std::string preedit;
    std::vector<std::string> candidates;
    bool connected = false;

    bool ensureConnected();
    void disconnect();
};

class WetypeEngine : public fcitx::InputMethodEngineV2 {
public:
    explicit WetypeEngine(fcitx::Instance *instance);
    ~WetypeEngine() override;

    std::vector<fcitx::InputMethodEntry> listInputMethods() override;
    void keyEvent(const fcitx::InputMethodEntry &entry,
                  fcitx::KeyEvent &event) override;
    void reset(const fcitx::InputMethodEntry &entry,
               fcitx::InputContextEvent &event) override;
    void deactivate(const fcitx::InputMethodEntry &entry,
                    fcitx::InputContextEvent &event) override;

    /* fcitx5 配置页通过这两个入口读写 WetypeConfig。 */
    const fcitx::Configuration *getConfig() const override;
    void setConfig(const fcitx::RawConfig &config) override;

    /* 候选窗点击选词时由 CandidateWord::select 调用。 */
    void commitByText(fcitx::InputContext *inputContext,
                      const std::string &text);

private:
    fcitx::Instance *instance_;
    fcitx::SimpleInputContextPropertyFactory<SessionState> factory_;

    std::string socketPath() const;
    SessionState *stateFor(fcitx::InputContext *inputContext);
    void updateUI(fcitx::InputContext *inputContext, SessionState *state);
    void clearState(fcitx::InputContext *inputContext, SessionState *state);
    void commit(fcitx::InputContext *inputContext, SessionState *state,
                const std::string &text);

    /* S11：把 WetypeConfig 用 config_set 推给宿主；失败只告警。 */
    std::string configRequest() const;
    void syncConfigToHost(const char *reason);

    WetypeConfig config_;
    wclient *configClient_ = nullptr;
    bool configSynced_ = false;
};

/* 候选词：点击时回调引擎完成上屏。 */
class WetypeCandidateWord : public fcitx::CandidateWord {
public:
    WetypeCandidateWord(fcitx::Text text, WetypeEngine *engine,
                        std::string value)
        : fcitx::CandidateWord(std::move(text)), engine_(engine),
          value_(std::move(value)) {}

    void select(fcitx::InputContext *inputContext) const override {
        engine_->commitByText(inputContext, value_);
    }

private:
    WetypeEngine *engine_;
    std::string value_;
};

} // namespace wetype_fcitx5

#endif
