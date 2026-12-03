// The manager's Save: nfscvita.cfg (after NFSUG2_VITA's launcher, MIT; Carbon has no mod files).

#include "save.h"
#include <platform/log.h>

namespace nfsc { namespace launcher {

void save(const cfgui::Configurator& ui, const std::string& configPath, pf::cfgfile::FileState configState,
          const std::string& gameFolder)
{
    (void)gameFolder;
    const bool unreadable = configState == pf::cfgfile::FileState::Unreadable;
    if ((unreadable || !ui.configChanges().empty()) && !pf::cfgfile::writeFile(configPath.c_str(), ui.savedConfig()))
        pf::logError("launcher: writing %s failed", configPath.c_str());
    pf::logInfo("launcher: saved %d changes", ui.changeCount());
}

}}
