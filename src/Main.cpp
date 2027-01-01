#include "Main.h"

#include "ll/api/mod/RegisterHelper.h"

namespace blur_effect {
#ifdef LL_PLAT_C
bool enableGlass();
bool disableGlass();
#endif

BlurEffect& BlurEffect::getInstance() {
    static BlurEffect instance;
    return instance;
}

bool BlurEffect::load() {
    getSelf().getLogger().debug("Loading...");
    getSelf().getLogger().debug("Author: PuceLi");
    // Code for loading the mod goes here.
    return true;
}

bool BlurEffect::enable() {
    getSelf().getLogger().debug("Enabling...");
#ifdef LL_PLAT_C
    return enableGlass();
#else
    return true;
#endif
}

bool BlurEffect::disable() {
    getSelf().getLogger().debug("Disabling...");
#ifdef LL_PLAT_C
    return disableGlass();
#else
    return true;
#endif
}

} // namespace blur_effect

LL_REGISTER_MOD(blur_effect::BlurEffect, blur_effect::BlurEffect::getInstance());

