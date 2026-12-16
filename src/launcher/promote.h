// Installs an unpacked VPK folder with the system's package installer (ScePromoterUtil), as VitaShell does: writes
// sce_sys/package/head.bin from param.sfo, then promotes the folder (the folder is moved into ux0:app).
// The head.bin preparation follows vitacompanion's promote.c (MIT); see THIRD_PARTY.md.
#pragma once

#include <string>

namespace promote
{

// 0 on success, else a negative error; detail says what failed.
int installFolder(const std::string& folder, std::string& detail);

// True when the title is installed (ux0:app/<title>/eboot.bin exists).
bool installed(const char* titleId);

}
