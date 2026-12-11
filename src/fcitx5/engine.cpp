#include "fcitx5/engine.h"

#include <fcitx-utils/keysym.h>
#include <fcitx-utils/log.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/text.h>
#include <fcitx/userinterface.h>

#include <cstdlib>
#include <cstring>

namespace wetype_fcitx5 {

namespace {

std::string getenvOrEmpty(const char *name)
{
    const char *value = std::getenv(name);

    return value != nullptr ? value : "";
}

} // namespace

SessionState::~SessionState()
{
    disconnect();
}

bool SessionState::ensureConnected()
{
    if (connected && wclient_connected(client)) {
        return true;
    }
    if (client == nullptr) {
        client = wclient_new();
        if (client == nullptr) {
            return false;
        }
    }
    const std::string socket = [] {
        const std::string overridePath = getenvOrEmpty("WETYPE_SOCKET");
        if (!overridePath.empty()) {
            return overridePath;
        }
        const std::string runtime = getenvOrEmpty("XDG_RUNTIME_DIR");
        if (!runtime.empty() && runtime[0] == '/') {
            return runtime + "/wetype-linux/host.sock";
        }
        const std::string home = getenvOrEmpty("HOME");
        if (!home.empty() && home[0] == '/') {
            return home + "/.local/share/wetype-linux/run/host.sock";
        }
        return std::string("/tmp/wetype-linux-host.sock");
    }();
    char error[256] = "";
    if (wclient_connect(client, socket.c_str(), error, sizeof(error)) != 0) {
        return false;
    }
    if (wclient_open(client, &session, error, sizeof(error)) != 0) {
        wclient_disconnect(client);
        session = 0;
        return false;
    }
    connected = true;
    return true;
}

void SessionState::disconnect()
{
    if (client != nullptr && connected && session != 0) {
        char error[128] = "";

        wclient_close(client, session, error, sizeof(error));
    }
    if (client != nullptr) {
        wclient_free(client);
        client = nullptr;
    }
    connected = false;
    session = 0;
    preedit.clear();
    candidates.clear();
}

std::string WetypeEngine::socketPath() const
{
    const std::string overridePath = getenvOrEmpty("WETYPE_SOCKET");

    if (!overridePath.empty()) {
        return overridePath;
    }
    const std::string runtime = getenvOrEmpty("XDG_RUNTIME_DIR");
    if (!runtime.empty() && runtime[0] == '/') {
        return runtime + "/wetype-linux/host.sock";
    }
    const std::string home = getenvOrEmpty("HOME");
    if (!home.empty() && home[0] == '/') {
        return home + "/.local/share/wetype-linux/run/host.sock";
    }
    return std::string("/tmp/wetype-linux-host.sock");
}

WetypeEngine::WetypeEngine(fcitx::Instance *instance)
    : fcitx::InputMethodEngineV2(), instance_(instance)
{
    instance_->inputContextManager().registerProperty("wetype-state",
                                                      &factory_);
    /*
     * 插件启动时先按默认值/已加载的配置推一次。AddonManager 随后会用磁盘
     * 上的 RawConfig 调 setConfig()，那时再推一次真实值。
     */
    syncConfigToHost("startup");
}

WetypeEngine::~WetypeEngine()
{
    if (configClient_ != nullptr) {
        wclient_free(configClient_);
        configClient_ = nullptr;
    }
    factory_.unregister();
}

const fcitx::Configuration *WetypeEngine::getConfig() const
{
    return &config_;
}

void WetypeEngine::setConfig(const fcitx::RawConfig &config)
{
    config_.load(config, true);
    configSynced_ = false;
    syncConfigToHost("config-change");
}

std::string WetypeEngine::configRequest() const
{
    const auto flag = [](bool value) { return value ? "true" : "false"; };
    std::string request = "{\"op\":\"config_set\",\"fuzzy\":{";

    request += "\"zh_z\":";
    request += flag(config_.fuzzyZhZ.value());
    request += ",\"ch_c\":";
    request += flag(config_.fuzzyChC.value());
    request += ",\"sh_s\":";
    request += flag(config_.fuzzyShS.value());
    request += ",\"nl\":";
    request += flag(config_.fuzzyNL.value());
    request += ",\"an_ang\":";
    request += flag(config_.fuzzyAnAng.value());
    request += ",\"en_eng\":";
    request += flag(config_.fuzzyEnEng.value());
    request += ",\"in_ing\":";
    request += flag(config_.fuzzyInIng.value());
    request += ",\"hui_fei\":";
    request += flag(config_.fuzzyHuiFei.value());
    request += ",\"huang_wang\":";
    request += flag(config_.fuzzyHuangWang.value());
    request += "},\"page_size\":";
    request += std::to_string(config_.candidatePageSize.value());
    request += ",\"phrases\":";
    request += flag(config_.phrasesEnabled.value());
    request += ",\"clipboard\":";
    request += flag(config_.clipboardEnabled.value());
    request += "}";
    return request;
}

void WetypeEngine::syncConfigToHost(const char *reason)
{
    if (configSynced_) {
        return;
    }
    if (configClient_ == nullptr) {
        configClient_ = wclient_new();
        if (configClient_ == nullptr) {
            FCITX_WARN() << "wetype: 无法分配配置下发客户端";
            return;
        }
        /* 配置只是尽力同步：宿主不在时不要卡住输入法。 */
        wclient_set_timeout(configClient_, 1000);
    }
    if (!wclient_connected(configClient_)) {
        char error[256] = "";

        if (wclient_connect(configClient_, socketPath().c_str(), error,
                            sizeof(error))
            != 0) {
            FCITX_WARN() << "wetype: 配置未下发（" << reason
                         << "）：无法连接宿主: " << error;
            return;
        }
    }
    {
        const std::string request = configRequest();
        char response[1024] = "";
        char error[256] = "";

        if (wclient_request(configClient_, request.c_str(), response,
                            sizeof(response), error, sizeof(error))
                != 0
            || std::strstr(response, "\"ok\":true") == nullptr) {
            FCITX_WARN() << "wetype: 配置未下发（" << reason << "）："
                         << (error[0] != '\0' ? error : "宿主返回失败");
            /*
             * 断开连接，下次（输入或配置变化时）重新连；不断开的话
             * wclient_connected() 会一直返回 true，请求写进已损坏的
             * 连接也不会触发重连。
             */
            wclient_disconnect(configClient_);
            return;
        }
    }
    configSynced_ = true;
    FCITX_INFO() << "wetype: 配置已下发（" << reason << "）";
}

std::vector<fcitx::InputMethodEntry> WetypeEngine::listInputMethods()
{
    std::vector<fcitx::InputMethodEntry> methods;

    fcitx::InputMethodEntry entry("wetype", "微信输入法", "zh_CN",
                                  "wetype");

    entry.setNativeName("微信输入法").setLabel("微").setIcon("wetype");
    methods.push_back(std::move(entry));
    return methods;
}

SessionState *WetypeEngine::stateFor(fcitx::InputContext *inputContext)
{
    return inputContext->propertyFor(&factory_);
}

void WetypeEngine::updateUI(fcitx::InputContext *inputContext,
                            SessionState *state)
{
    fcitx::Text preedit(state->preedit);
    inputContext->inputPanel().setPreedit(preedit);

    auto candidateList = std::make_unique<fcitx::CommonCandidateList>();
    candidateList->setPageSize(config_.candidatePageSize.value());
    for (const auto &text : state->candidates) {
        candidateList->append(
            std::make_unique<WetypeCandidateWord>(fcitx::Text(text), this,
                                                  text));
    }
    candidateList->setCursorIndex(0);
    inputContext->inputPanel().setCandidateList(std::move(candidateList));
    inputContext->updatePreedit();
    inputContext->updateUserInterface(
        fcitx::UserInterfaceComponent::InputPanel);
}

void WetypeEngine::clearState(fcitx::InputContext *inputContext,
                              SessionState *state)
{
    state->preedit.clear();
    state->candidates.clear();
    inputContext->inputPanel().setPreedit(fcitx::Text());
    inputContext->inputPanel().setCandidateList(nullptr);
    inputContext->updatePreedit();
    inputContext->updateUserInterface(
        fcitx::UserInterfaceComponent::InputPanel);
}

void WetypeEngine::commit(fcitx::InputContext *inputContext,
                          SessionState *state, const std::string &text)
{
    if (!text.empty()) {
        inputContext->commitString(text);
    }
    clearState(inputContext, state);
}

void WetypeEngine::reset(const fcitx::InputMethodEntry &entry,
                         fcitx::InputContextEvent &event)
{
    (void)entry;
    fcitx::InputContext *inputContext = event.inputContext();
    SessionState *state = stateFor(inputContext);

    if (state->connected && state->client != nullptr) {
        char error[128] = "";

        wclient_reset(state->client, state->session, error, sizeof(error));
    }
    clearState(inputContext, state);
}

void WetypeEngine::deactivate(const fcitx::InputMethodEntry &entry,
                              fcitx::InputContextEvent &event)
{
    reset(entry, event);
}

void WetypeEngine::commitByText(fcitx::InputContext *inputContext,
                                const std::string &text)
{
    SessionState *state = stateFor(inputContext);
    char committed[WCLIENT_TEXT_CAP] = "";
    char error[128] = "";

    if (state->ensureConnected()) {
        wclient_select(state->client, state->session, 0, text.c_str(),
                       committed, sizeof(committed), error, sizeof(error));
    }
    const std::string output =
        committed[0] != '\0' ? std::string(committed) : text;
    commit(inputContext, state, output);
}

void WetypeEngine::keyEvent(const fcitx::InputMethodEntry &entry,
                            fcitx::KeyEvent &event)
{
    (void)entry;
    if (event.isRelease()) {
        return;
    }
    fcitx::InputContext *inputContext = event.inputContext();
    SessionState *state = stateFor(inputContext);
    const fcitx::Key key = event.rawKey();
    const fcitx::KeySym sym = key.sym();
    const fcitx::KeyStates states = key.states();

    if (states.testAny(fcitx::KeyState::Ctrl)
        || states.testAny(fcitx::KeyState::Alt)
        || states.testAny(fcitx::KeyState::Super)) {
        return;
    }
    if (!state->ensureConnected()) {
        return;
    }
    if (!configSynced_) {
        /* 宿主可能比 fcitx5 晚启动；首次输入时补一次下发。 */
        syncConfigToHost("session");
    }
    const bool composing = !state->preedit.empty();

    if (composing && sym == FcitxKey_Escape) {
        char error[128] = "";

        wclient_reset(state->client, state->session, error, sizeof(error));
        clearState(inputContext, state);
        event.filterAndAccept();
        return;
    }
    if (composing && sym == FcitxKey_BackSpace) {
        char error[128] = "";

        wclient_reset(state->client, state->session, error, sizeof(error));
        clearState(inputContext, state);
        event.filterAndAccept();
        return;
    }
    if (composing && sym == FcitxKey_space && !state->candidates.empty()) {
        char committed[WCLIENT_TEXT_CAP] = "";
        char error[128] = "";

        if (wclient_select(state->client, state->session, 1, nullptr,
                           committed, sizeof(committed), error,
                           sizeof(error)) == 0) {
            commit(inputContext, state, committed);
            event.filterAndAccept();
            return;
        }
    }
    if (composing && sym >= FcitxKey_1 && sym <= FcitxKey_9) {
        const int index = static_cast<int>(sym - FcitxKey_1) + 1;

        if (index <= static_cast<int>(state->candidates.size())) {
            char committed[WCLIENT_TEXT_CAP] = "";
            char error[128] = "";

            if (wclient_select(state->client, state->session, index, nullptr,
                               committed, sizeof(committed), error,
                               sizeof(error)) == 0) {
                commit(inputContext, state, committed);
                event.filterAndAccept();
                return;
            }
        }
    }
    if (sym >= 0x20 && sym <= 0x7e) {
        char preedit[WCLIENT_TEXT_CAP] = "";
        char candidates[WCLIENT_MAX_CANDIDATES][WCLIENT_TEXT_CAP];
        size_t count = 0;
        char error[128] = "";

        if (wclient_key(state->client, state->session,
                        static_cast<char>(sym), preedit, sizeof(preedit),
                        candidates, WCLIENT_MAX_CANDIDATES, &count, error,
                        sizeof(error)) != 0) {
            return;
        }
        state->preedit = preedit;
        state->candidates.clear();
        for (size_t i = 0; i < count; i++) {
            state->candidates.emplace_back(candidates[i]);
        }
        updateUI(inputContext, state);
        event.filterAndAccept();
    }
}

} // namespace wetype_fcitx5
