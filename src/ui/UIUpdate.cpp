#include "UIUpdate.h"
#include "UIManager.h"
#include "UISectionHeader.h"
#include "../update/Updater.h"
#include "../utils/TranslationManager.h"

#include <imgui.h>

#include <cstdio>

namespace
{
    // T() with "{0}"/"{1}" replaced.
    std::string Tf(const std::string &key, const std::string &a, const std::string &b = {})
    {
        std::string s = T(key);
        size_t p;
        if ((p = s.find("{0}")) != std::string::npos) s.replace(p, 3, a);
        if ((p = s.find("{1}")) != std::string::npos) s.replace(p, 3, b);
        return s;
    }

    std::string megabytes(uint64_t bytes)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        return buf;
    }
}

UIUpdate::UIUpdate(UIManager *uiManager) : m_uiManager(uiManager) {}

void UIUpdate::render()
{
    Updater &up = Updater::instance();
    const Updater::Snapshot s = up.snapshot();

    // Startup check found something new: open once per release, unless
    // the user skipped that release.
    if (s.state == Updater::State::Available && !s.userInitiated &&
        s.latestTag != m_autoShownTag &&
        s.latestTag != m_uiManager->getUpdateSkippedVersion())
    {
        m_autoShownTag = s.latestTag;
        m_visible = true;
    }

    if (!m_visible) return;

    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_Appearing);
    if (!ImGui::Begin((T("update.title") + "###update").c_str(), &m_visible,
                      ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::End();
        return;
    }

    ImGui::TextDisabled("%s", Tf("update.current", s.currentVersion).c_str());
    ImGui::Separator();

    const bool installable = s.kind != Updater::InstallKind::Manual;

    switch (s.state)
    {
    case Updater::State::Idle:
        if (ImGui::Button(T("update.check_now").c_str())) up.checkAsync(true);
        break;

    case Updater::State::Checking:
        ImGui::TextUnformatted(T("update.checking").c_str());
        break;

    case Updater::State::UpToDate:
        ImGui::TextUnformatted(Tf("update.up_to_date", s.latestTag).c_str());
        if (ImGui::Button(T("update.check_now").c_str())) up.checkAsync(true);
        break;

    case Updater::State::Failed:
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 500.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s",
                           Tf("update.failed", s.error).c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button(T("update.try_again").c_str()))
        {
            // A failed download retries the download; a failed check
            // checks again.
            if (!s.latestTag.empty() && installable) up.downloadAsync();
            else up.checkAsync(true);
        }
        ImGui::SameLine();
        if (ImGui::Button(T("update.open_page").c_str())) up.openReleasePage();
        break;

    case Updater::State::Available:
    {
        ImGui::TextUnformatted(Tf("update.available", s.latestTag).c_str());
        if (!s.releaseNotes.empty() &&
            ImGui::CollapsingHeader(T("update.release_notes").c_str()))
        {
            ImGui::BeginChild("##notes", ImVec2(500, 220), true);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(s.releaseNotes.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndChild();
        }
        ImGui::Spacing();
        if (installable)
        {
            if (ImGui::Button(T("update.download_install").c_str())) up.downloadAsync();
            ImGui::SameLine();
        }
        else
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 500.0f);
            ImGui::TextDisabled("%s", Tf("update.manual_only", s.manualReason).c_str());
            ImGui::PopTextWrapPos();
        }
        if (ImGui::Button(T("update.open_page").c_str())) up.openReleasePage();
        ImGui::SameLine();
        if (ImGui::Button(T("update.skip").c_str()))
        {
            m_uiManager->setUpdateSkippedVersion(s.latestTag);
            m_uiManager->saveConfig();
            m_visible = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(T("update.later").c_str())) m_visible = false;
        break;
    }

    case Updater::State::Downloading:
    {
        ImGui::TextUnformatted(Tf("update.downloading", s.latestTag).c_str());
        const float frac = s.bytesTotal
                               ? static_cast<float>(s.bytesDone) / static_cast<float>(s.bytesTotal)
                               : 0.0f;
        const std::string label = s.bytesTotal
                                      ? megabytes(s.bytesDone) + " / " + megabytes(s.bytesTotal)
                                      : megabytes(s.bytesDone);
        ImGui::ProgressBar(frac, ImVec2(500, 0), label.c_str());
        if (ImGui::Button(T("update.cancel").c_str())) up.cancel();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", T("update.downloading_hint").c_str());
        break;
    }

    case Updater::State::Ready:
    {
        ImGui::TextUnformatted(Tf("update.ready", s.latestTag).c_str());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 500.0f);
        if (m_uiManager->getStreamingActive() || m_uiManager->getRecordingActive())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s",
                               T("update.ready_busy").c_str());
        }
        if (s.kind == Updater::InstallKind::WindowsInstaller)
            ImGui::TextDisabled("%s", T("update.ready_windows").c_str());
        if (s.kind == Updater::InstallKind::LinuxTarball)
            ImGui::TextDisabled("%s", T("update.ready_tarball").c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button(T("update.restart_now").c_str()))
        {
            m_uiManager->saveConfig();
            up.requestInstallAndRestart();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("update.later").c_str())) m_visible = false;
        break;
    }
    }

    ImGui::Separator();
    bool onStartup = m_uiManager->getUpdateCheckOnStartup();
    if (ImGui::Checkbox(T("preferences.updates.on_startup").c_str(), &onStartup))
    {
        m_uiManager->setUpdateCheckOnStartup(onStartup);
        m_uiManager->saveConfig();
    }

    ImGui::End();
}
