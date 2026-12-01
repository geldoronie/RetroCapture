#pragma once

#include <string>

class UIManager;

/**
 * "Update" window: shows the in-app updater's state (src/update/Updater)
 * and its actions — download and install, skip this version, open the
 * release page, restart now.
 *
 * Opens by itself once when the startup check finds a newer release that
 * the user hasn't skipped; Help → Check for updates opens it on demand.
 */
class UIUpdate
{
public:
    explicit UIUpdate(UIManager *uiManager);

    void render();
    void setVisible(bool visible) { m_visible = visible; }
    bool isVisible() const        { return m_visible; }

private:
    UIManager  *m_uiManager = nullptr;
    bool        m_visible   = false;
    // Tag the startup popup already opened for, so closing it sticks for
    // the rest of the session.
    std::string m_autoShownTag;
};
