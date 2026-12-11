#include "fcitx5/engine.h"

#include <fcitx-utils/keysym.h>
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
}

WetypeEngine::~WetypeEngine()
{
    factory_.unregister();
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
    candidateList->setPageSize(10);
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
