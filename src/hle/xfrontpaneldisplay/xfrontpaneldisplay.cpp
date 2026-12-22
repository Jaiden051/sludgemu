// XFrontPanelDisplay.dll: the screen and buttons on the front of development kits. Retail consoles have none.

#include <windows.h>

#include "hle/hle.h"

static bool WINAPI XFrontPanelIsSupported() {
    return false;
}

static const HleExport k_exports[] = {
    HLE_EXPORT(XFrontPanelIsSupported),
};

extern const HleModule g_hle_module_xfrontpaneldisplay = {"XFrontPanelDisplay.dll", k_exports,
                                                          ARRAY_COUNT(k_exports)};
