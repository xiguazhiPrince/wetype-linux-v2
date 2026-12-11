#include <fcitx/addonfactory.h>
#include <fcitx/addonmanager.h>
#include <fcitx/instance.h>

#include "fcitx5/engine.h"

namespace {

class WetypeAddonFactory : public fcitx::AddonFactory {
public:
    fcitx::AddonInstance *create(fcitx::AddonManager *manager) override
    {
        return new wetype_fcitx5::WetypeEngine(manager->instance());
    }
};

} // namespace

FCITX_ADDON_FACTORY(WetypeAddonFactory);
