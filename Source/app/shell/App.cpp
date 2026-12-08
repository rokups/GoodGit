#include "shell/App.hpp"

#include "panels/RebasePanel.hpp"
#include "platform/Platform.hpp"
#include "shell/Session.hpp"
#include "shell/Theme.hpp"
#include "util/Env.hpp"
#include "util/Frames.hpp"
#include "util/Logging.hpp"
#include "util/Ui.hpp"

#include <libgg/GitRunner.hpp>
#include <libgg/Launch.hpp>
#include <libgg/SequenceEditorLink.hpp>

#include <SDL3/SDL.h>
#include "shell/Widgets.hpp"

#include <IconsMaterialSymbols.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <nfd.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <thread>

namespace ggui {

namespace fs = std::filesystem;

namespace {

App* g_app = nullptr;

// ---- imgui.ini: custom handler for the main window placement --------------------------------

void* iniReadOpen(ImGuiContext*, ImGuiSettingsHandler*, const char* name)
{
    return std::strcmp(name, "Main") == 0 ? static_cast<void*>(g_app) : nullptr;
}

void iniReadLine(ImGuiContext*, ImGuiSettingsHandler*, void* entry, const char* line)
{
    if (!entry)
        return;
    auto& d = static_cast<App*>(entry)->settings().data();
    int a = 0, b = 0;
    if (std::sscanf(line, "Pos=%d,%d", &a, &b) == 2) {
        d.windowX = a;
        d.windowY = b;
    } else if (std::sscanf(line, "Size=%d,%d", &a, &b) == 2) {
        d.windowW = a;
        d.windowH = b;
    } else if (std::sscanf(line, "Maximized=%d", &a) == 1) {
        d.windowMaximized = a != 0;
    }
}

void iniWriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf)
{
    // (Registered by the App, which sets g_app first.)
    SDL_Window* w = g_app->platform().window();
    int x = 0, y = 0, width = 0, height = 0;
    SDL_GetWindowPosition(w, &x, &y);
    SDL_GetWindowSize(w, &width, &height);
    const bool maximized = (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) != 0;
    buf->appendf("[%s][Main]\nPos=%d,%d\nSize=%d,%d\nMaximized=%d\n\n", handler->TypeName, x, y, width, height,
        maximized ? 1 : 0);
}


} // namespace

bool iconButton(const char* icon, const char* id, const char* tooltip, bool enabled, int corners)
{
    ImGui::BeginDisabled(!enabled);
    // The "##tb_x" ids become "###tb_x": the ID does not depend on the icon glyph.
    char label[128];
    std::snprintf(label, sizeof(label), "%s#%s", icon, id);
    const bool clicked = corners == 0 ? ImGui::Button(label) : ggui::buttonCorners(label, corners);
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        ggui::tooltip("%s", tooltip);
    return clicked;
}

App::App(Platform& platform, AppOptions options)
    : m_platform(platform), m_options(std::move(options)), m_settings(m_io)
{
    g_app = this;
    if (const std::string ms = getEnv("GGUI_WORKTREE_REFRESH_MS"); !ms.empty())
        if (const int value = std::atoi(ms.c_str()); value > 0)
            m_worktreeInterval = std::chrono::milliseconds(value);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // imgui.ini is loaded/saved asynchronously by Settings
    ImGuiSettingsHandler handler;
    handler.TypeName = "GGUIWindow";
    handler.TypeHash = ImHashStr("GGUIWindow");
    handler.ReadOpenFn = iniReadOpen;
    handler.ReadLineFn = iniReadLine;
    handler.WriteAllFn = iniWriteAll;
    ImGui::AddSettingsHandler(&handler);
    m_settings.registerIniHandler();
    ggui::treeRegisterIniHandler();

    theme().loadFonts();
    applyTheme();
    m_welcomePath = m_options.initialPath;
    // ggui answers git's credential prompts through git-gg (GIT_ASKPASS / SSH_ASKPASS, T1).
    fs::path gitGg = fs::path(executableDir()) / "git-gg";
#ifdef _WIN32
    gitGg += ".exe";
#endif
    if (!m_askpass.start(gitGg))
        spdlog::warn("askpass bridge unavailable");
    // plain git rebase -i hands its list to the todo editor (sequence.editor = git gg sequence-editor).
    if (!m_sequenceEditor.start())
        spdlog::warn("todo editor link unavailable");
    m_settings.load([this](const std::string& ini) { onSettingsLoaded(ini); });
}

App::~App()
{
    shutdown();
    g_app = nullptr;
}

void App::shutdown()
{
    m_pickerGate->close(); // first: no picker result may queue a callback for a closing Session
    m_askpass.cancelAll();
    m_sequenceEditor.cancelAll();
    m_clone.cancel();
    if (m_session) {
        m_session->cancelAll();
        m_session.reset();
    }
    m_closing.clear();
    m_sequenceEditor.stop();
    m_sequenceOpen = 0;
    if (m_settings.loaded()) {
        m_settings.save();
        size_t size = 0;
        const char* ini = ImGui::SaveIniSettingsToMemory(&size);
        m_settings.saveIni(std::string(ini, size));
    }
    m_io.flush();
}

bool App::idle() const
{
    if (!m_settings.loaded() || !m_io.idle() || !m_summaries.idle() || !m_listSummaries.idle() || m_pickersRunning > 0 || m_pendingOpens > 0)
        return false;
    if (m_clone.state() == core::CloneService::State::Running)
        return false;
    if (m_session && !m_session->idle())
        return false;
    if (!m_closing.empty()) // a retired session still watches its folder (Windows cannot delete it then)
        return false;
    return m_posted.empty();
}

void App::resetForTest()
{
    // Git processes waiting for a credentials answer would never finish: refuse the prompts
    // and stop a clone before joining anything.
    m_askpass.cancelAll();
    m_sequenceEditor.cancelAll();
    m_sequenceOpen = m_sequenceNoticed = 0;
    m_heldPick = nullptr; // a held test pick must not reach the next test
    m_clone.cancel();
    if (m_session) {
        m_session->cancelAll();
        m_session.reset();
    }
    m_closing.clear();
    m_io.flush();
    m_io.pump();
    // Work of an earlier test must not reach the next test: drop posted work and stale opens.
    m_posted.clear();
    ++m_generation;
    m_pendingOpens = 0;
    m_errorTitle.clear();
    m_errorMessage.clear();
    m_toasts.clear();
    m_showSettings = false;
    m_dialogs.closeAll();
    m_updater.reset();
    m_updaterConfig.reset();
    m_restartForUpdate = false;
    // The App outlives the tests: a Quit request of an earlier test must not show in the next one.
    m_quit = false;
    m_quitRequests = 0;
    m_clone.reset();
    m_configLoaded = false;
    m_configEdit.clear();
    m_configSeen.clear();
    m_recentInfo.clear();
    m_listInfo.clear();
    m_liveValid = false;
    indexSummaries();
    m_recentFilter.text.clear();
    m_welcomePath.clear();
    m_autoOpenDone = true;
    m_iniApplied = false;
    ImGui::ClearIniSettings();
    ImGui::CloseCurrentPopup();
    m_settings.load([this](const std::string& ini) { onSettingsLoaded(ini); });
    m_io.flush();
    m_io.pump();
}

// The ini load binds each window that was active in the last frame to its saved dock node
// (DockContextBuildAddWindowsToNodes). Dear ImGui does not check that the node is a leaf.
// A saved DockId of a hidden window can name a split node. Remove such a window from the node.
static void undockWindowsOnSplitNodes()
{
    ImGuiContext& g = *ImGui::GetCurrentContext();
    const std::vector<ImGuiWindow*> windows(g.Windows.begin(), g.Windows.end());
    for (ImGuiWindow* w : windows) {
        if (!w->DockNode || !w->DockNode->IsSplitNode())
            continue;
        ImGui::DockContextProcessUndockWindow(&g, w, false); // false: the node stays
        w->DockId = 0;
    }
}

void App::onSettingsLoaded(const std::string& iniText)
{
    spdlog::info("settings loaded from {}: scale={:.2f} theme={} recent={}", Settings::prefDir().string(),
        m_settings.data().uiScale, m_settings.data().theme == Theme::Light ? "light" : "dark",
        m_settings.data().recent.size());
    applyTheme();
    setLogLevel(m_settings.data().logTrace);
    if (!m_settings.data().loadWarning.empty()) {
        notify(Notice::Warning, "Settings", m_settings.data().loadWarning);
        m_settings.data().loadWarning.clear();
    }
    if (!iniText.empty()) {
        ImGui::LoadIniSettingsFromMemory(iniText.c_str(), iniText.size());
        undockWindowsOnSplitNodes();
    }
    m_layoutPending = iniText.find("[Docking]") == std::string::npos;
    m_iniApplied = true;
    const auto& d = m_settings.data();
    if (!m_platform.headless() && d.windowW > 200 && d.windowH > 200) {
        SDL_SetWindowSize(m_platform.window(), d.windowW, d.windowH);
        if (d.windowX >= 0 && d.windowY >= 0)
            SDL_SetWindowPosition(m_platform.window(), d.windowX, d.windowY);
        if (d.windowMaximized)
            SDL_MaximizeWindow(m_platform.window());
    }
    requestSummaries();
    showUpdateResult();
    if (!m_autoOpenDone && m_options.autoOpen && !m_options.initialPath.empty()) {
        m_autoOpenDone = true;
        openRepository(m_options.initialPath);
    }
}

void App::showUpdateResult()
{
    // Only a real start (autoOpen): a test run must not delete the files of an update.
    if (m_updateResultTaken || !m_options.autoOpen)
        return;
    m_updateResultTaken = true;
    const auto result = update::takeResult(gg::selfExecutable().parent_path());
    if (!result)
        return;
    if (*result == "ok") {
        const std::string commit = shortCommit(buildInfo().commit);
        notify(Notice::Info, "Update", commit.empty() ? std::string("Updated ggui") : "Updated to " + commit);
        return;
    }
    // "failed: <step>", with a second line "failed: undo" when the old files could not be put back.
    std::string text = *result;
    std::replace(text.begin(), text.end(), '\n', ';');
    std::erase(text, '\r');
    if (text.find("failed: undo") != std::string::npos) {
        notify(Notice::Warning, "Update failed", text + ". The install is incomplete. Reinstall ggui.");
        return;
    }
    notify(Notice::Warning, "Update failed", text + ". ggui runs the previous build.");
}

void App::applyTheme()
{
    const auto& d = m_settings.data();
    theme().apply(d.theme, d.uiScale);
}

void App::requestSummaries()
{
    m_summariesRequested = true;
    const auto& d = m_settings.data();
    m_summaries.request(std::vector<fs::path>(d.recent.begin(), d.recent.end()));
    // The listed repositories that are recent are read by the request above.
    const std::set<std::string> recent(d.recent.begin(), d.recent.end());
    std::set<std::string> seen;
    std::vector<fs::path> others;
    for (const auto& entry : d.repositories)
        if (!recent.count(entry.path) && seen.insert(entry.path).second)
            others.emplace_back(entry.path);
    // A row keeps its detail until the new result comes: only the entries of repositories that left the list go.
    std::erase_if(m_listInfo, [&](const core::RepoSummary& info) {
        const std::string path = info.path.string();
        return !recent.count(path) && std::none_of(d.repositories.begin(), d.repositories.end(), [&](const auto& entry) { return entry.path == path; });
    });
    indexSummaries();
    if (!others.empty())
        m_listSummaries.request(others);
}

void App::indexSummaries()
{
    m_summaryIndex.clear();
    for (const auto* infos : {&m_listInfo, &m_recentInfo})
        for (const auto& info : *infos)
            m_summaryIndex[info.path] = &info;
}

void App::pumpSummaries()
{
    // Read before the polls: when both services are idle, all their results are already in the queues.
    const bool settled = m_summariesRequested && m_summaries.idle() && m_listSummaries.idle();
    const auto listed = m_listSummaries.poll();
    for (const auto& info : listed) {
        const auto it = std::find_if(m_listInfo.begin(), m_listInfo.end(), [&](const core::RepoSummary& old) { return old.path == info.path; });
        if (it == m_listInfo.end())
            m_listInfo.push_back(info);
        else
            *it = info;
    }
    auto results = m_summaries.poll();
    const bool recentRead = !results.empty();
    if (recentRead)
        m_recentInfo = std::move(results);
    if (!listed.empty() || recentRead)
        indexSummaries();
    // Once per start, after the summaries of all listed repositories arrived: one toast for the unusable ones. It also
    // covers a first recent repository that the auto-open below skips.
    if (settled && !m_unavailableToastDone) {
        m_unavailableToastDone = true;
        if (const int unavailable = unavailableRepoCount(m_recentInfo, m_listInfo); unavailable > 0)
            notify(Notice::Warning, "Repositories",
                unavailable == 1 ? std::string("1 listed repository is not available.")
                                 : std::to_string(unavailable) + " listed repositories are not available.");
    }
    if (!recentRead)
        return;
    // Auto-open the most recent repository that still exists (§4.1).
    if (!m_autoOpenDone && m_options.autoOpen && m_options.initialPath.empty() && !m_session) {
        m_autoOpenDone = true;
        for (const auto& r : m_recentInfo)
            if (r.exists) {
                openRepository(r.path, true);
                break;
            }
    }
}

void App::pumpWorktrees()
{
    // The results first: a read of a repository that is not expanded any more still updates its list.
    for (auto& read : m_summaries.pollWorktrees()) {
        m_worktreePending.erase(read.key);
        if (read.worktrees.empty())
            continue; // the read failed: the list of the last summary stays
        for (auto* infos : {&m_listInfo, &m_recentInfo})
            for (auto& info : *infos)
                if (info.path == read.path && info.exists)
                    info.worktrees = read.worktrees; // the summary index points at the entry: it stays valid
    }
    const std::set<std::string> noted = std::exchange(m_worktreeNoted, {});
    // A node that is not expanded any more starts over when it is expanded again.
    std::erase_if(m_worktreeRequested, [&](const auto& entry) { return !noted.count(entry.first); });
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::string> due;
    for (const auto& path : noted) {
        if (m_worktreePending.count(path))
            continue;
        const auto it = m_worktreeRequested.find(path);
        if (it != m_worktreeRequested.end() && now - it->second < m_worktreeInterval)
            continue;
        m_worktreeRequested[path] = now;
        m_worktreePending.insert(path);
        due.push_back(path);
    }
    if (!due.empty())
        m_summaries.requestWorktrees(due);
}

void App::updateLiveSummary()
{
    m_liveValid = false;
    if (!m_session || !m_session->opened() || !m_session->snapshot())
        return;
    const core::Snapshot& snap = *m_session->snapshot();
    m_liveSummary = core::RepoSummary();
    m_liveSummary.path = currentRepoKey();
    m_liveSummary.exists = true;
    m_liveSummary.health = core::RepoSummary::Health::Ok;
    m_liveSummary.detached = snap.headDetached;
    m_liveSummary.branch = snap.headDetached ? std::string() : snap.headBranch;
    if (const core::BranchInfo* b = snap.currentBranch()) {
        m_liveSummary.upstream = b->upstream;
        m_liveSummary.ahead = b->ahead;
        m_liveSummary.behind = b->behind;
    }
    m_liveValid = true;
}

bool App::openRepository(const fs::path& path, bool quiet)
{
    if (path.empty())
        return true;
    // Before any claim or pending count: "Keep open" changes no state.
    if (confirmLeave([this, path, quiet] { openChecked(path, quiet); }, true))
        return true;
    if (!quiet)
        notify(Notice::Info, "Open", "Close the open dialog first, then try again.");
    return false;
}

void App::openChecked(const fs::path& path, bool quiet)
{
    // G2: git must be present and new enough; checked (off the UI thread) before every open.
    // The open is pending until the check ends either way (Retry starts a new open).
    ++m_pendingOpens;
    const unsigned gen = m_generation;
    checkGit(
        [this, path, quiet, gen](bool ok) {
            if (gen != m_generation)
                return; // a test reset already zeroed the count
            if (ok) {
                openUnlessOpenElsewhere(path, quiet); // the open stays pending until it is decided
                return;
            }
            --m_pendingOpens;
        },
        [this, path, quiet, gen] {
            if (gen == m_generation)
                openChecked(path, quiet);
        });
}

void App::openUnlessOpenElsewhere(const fs::path& path, bool quiet)
{
    const std::string own = (m_session && m_session->opened()) ? m_session->snapshot()->gitDir.string() : std::string();
    const unsigned gen = m_generation;
    m_io.post([this, path, quiet, own, gen]() -> std::function<void()> {
        std::error_code ec;
        fs::path abs = fs::absolute(path, ec);
        if (ec)
            abs = path;
        // Not a repository: the normal open reports it.
        const fs::path gitDir = gg::seqlink::resolveGitDir(abs.lexically_normal());
        bool elsewhere = false;
        if (!gitDir.empty()) {
            const std::string key = gg::seqlink::gitDirKey(gitDir);
            // The repository this process has open stays as it was (it is reopened here).
            if (own.empty() || gg::seqlink::gitDirKey(own) != key)
                elsewhere = gg::seqlink::raiseOther(key, processId());
        }
        return [this, path, quiet, gitDir, elsewhere, gen] {
            if (gen != m_generation)
                return;
            --m_pendingOpens;
            if (elsewhere) {
                if (!quiet)
                    notify(Notice::Info, "Open", "Already open in another ggui window");
                return;
            }
            // The registry names the repository before its session exists.
            m_claimedGitDir = gitDir.string();
            m_sequenceEditor.claim(m_claimedGitDir);
            openNow(path);
        };
    });
}

// Dialog buttons capture the Session or its Actions, so no dialog may outlive the Session (GG-78).
void App::retireSession()
{
    m_dialogs.closeAll();
    m_session->retire();
    m_closing.push_back(std::move(m_session));
}

bool App::confirmLeave(std::function<void()> go, bool opening)
{
    const std::string job = m_session ? m_session->actions().busy() : std::string();
    if (job.empty()) {
        go();
        return true;
    }
    if (m_dialogs.anyOpen())
        return false; // one question at a time
    Form f;
    f.title = "A job is running";
    f.message = "\"" + job + "\" is still running. " + (opening ? "Opening another" : "Closing the") + " repository cancels it.";
    // Posted: retireSession closes all dialogs, and this runs inside the dialog draw.
    f.buttons.push_back({opening ? "Cancel the job and open" : "Cancel the job and close", [this, go](Form&) { post(go); }});
    f.buttons.back().danger = true;
    f.buttons.push_back({"Keep open", {}});
    m_dialogs.open(std::move(f));
    return true;
}

void App::openNow(const fs::path& path)
{
    if (m_session) {
        m_session->cancelAll();
        retireSession();
        // Refuse git-gg hand-overs for the old repository now, not on the next frame.
        m_sequenceEditor.setRepository({});
        // The stored summary of the old repository is read anew: a push or a commit changed it while it was open.
        requestSummaries();
    }
    clearError();
    std::error_code ec;
    fs::path abs = fs::absolute(path, ec);
    if (ec)
        abs = path;
    abs = abs.lexically_normal();
    std::string s = abs.string();
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\'))
        s.pop_back();
    spdlog::info("opening {}", s);
    m_session = std::make_unique<Session>(*this, fs::path(s));
}

void App::checkGit(std::function<void(bool ok)> done, std::function<void()> retry)
{
    m_git.running = true;
    m_io.post([this, done, retry]() -> std::function<void()> {
        gg::RunRequest r;
        r.args = {"git", "--version"};
        r.gitEnvironment = false;
        const gg::RunResult res = gg::run(r);
        GitCheck result;
        result.done = true;
        result.found = !res.startFailed && res.exitCode == 0;
        if (result.found) {
            // "git version 2.55.0" (vendor suffixes such as ".windows.1" are ignored).
            const std::string text = gg::trim(res.out);
            const auto pos = text.find_first_of("0123456789");
            result.version = pos == std::string::npos ? text : text.substr(pos);
            int major = 0, minor = 0;
            std::sscanf(result.version.c_str(), "%d.%d", &major, &minor);
            result.supported = major > 2 || (major == 2 && minor >= 36);
        }
        return [this, result, done, retry] {
            m_git = result;
            const bool ok = result.found && result.supported;
            done(ok);
            if (!ok) {
                Form f;
                f.title = "Git required";
                f.message = result.found ? "ggui needs git 2.36 or newer. Found git " + result.version + "."
                                         : "ggui needs git (2.36 or newer), but git was not found on PATH.";
                f.message += "\n\nInstall or update git, then choose Retry.";
                f.buttons.push_back({"Retry", [retry](Form&) { retry(); }});
                f.buttons.push_back({"Quit", [this](Form&) { requestQuit(); }});
                m_dialogs.open(std::move(f));
            }
        };
    });
}

bool App::closeRepository()
{
    if (!m_session)
        return true;
    if (confirmLeave([this] { closeNow(); }))
        return true;
    notify(Notice::Info, "Close", "Close the open dialog first, then try again.");
    return false;
}

void App::closeNow()
{
    if (!m_session)
        return;
    spdlog::info("closing {}", m_session->path().string());
    m_session->cancelAll();
    retireSession();
    // Refuse git-gg hand-overs for this repository now, not on the next frame.
    m_sequenceEditor.setRepository({});
    requestSummaries();
}

void App::pickFolder(const std::string& title, std::function<void(std::string)> done)
{
    // Test hook (§8.1): the native dialog cannot be driven by the test engine; a scenario
    // provides the answer through GGUI_TEST_PICK_PATH instead.
    const std::string testPick = getEnv("GGUI_TEST_PICK_PATH");
    if (!testPick.empty() || getEnv("GGUI_TEST_PICK_CANCEL") == "1") {
        post([done, testPick] { done(testPick); });
        return;
    }
    // COVERAGE_EXCL_START: native picker integration (needs a desktop session).
    ++m_pickersRunning;
    std::thread([this, gate = m_pickerGate, title, done] {
        std::string result;
        if (NFD_Init() == NFD_OKAY) {
            nfdu8char_t* out = nullptr;
            nfdpickfolderu8args_t args{};
            if (NFD_PickFolderU8_With(&out, &args) == NFD_OKAY && out) {
                result = out;
                NFD_FreePathU8(out);
            }
            NFD_Quit();
        }
        (void)title;
        // The gate is closed in shutdown, so a late dialog result does not reach m_io.
        gate->post([this, done, result] {
            m_io.post([this, done, result]() -> std::function<void()> {
                return [this, done, result] {
                    --m_pickersRunning;
                    done(result);
                };
            });
        });
    }).detach();
    // COVERAGE_EXCL_STOP
}

void App::pickSaveFile(const std::string& title, const std::string& defaultName, std::function<void(std::string)> done)
{
    const std::string testPick = getEnv("GGUI_TEST_PICK_PATH");
    // Test hook: keep the result until deliverHeldPick(), as a slow native dialog does.
    if (!testPick.empty() && getEnv("GGUI_TEST_PICK_HOLD") == "1") {
        m_heldPick = [done, testPick] { done(testPick); };
        return;
    }
    if (!testPick.empty() || getEnv("GGUI_TEST_PICK_CANCEL") == "1") {
        post([done, testPick] { done(testPick); });
        return;
    }
    // COVERAGE_EXCL_START: native picker integration (needs a desktop session).
    ++m_pickersRunning;
    std::thread([this, gate = m_pickerGate, title, defaultName, done] {
        std::string result;
        if (NFD_Init() == NFD_OKAY) {
            nfdu8char_t* out = nullptr;
            nfdsavedialogu8args_t args{};
            args.defaultName = defaultName.c_str();
            if (NFD_SaveDialogU8_With(&out, &args) == NFD_OKAY && out) {
                result = out;
                NFD_FreePathU8(out);
            }
            NFD_Quit();
        }
        (void)title;
        // The gate is closed in shutdown, so a late dialog result does not reach m_io.
        gate->post([this, done, result] {
            m_io.post([this, done, result]() -> std::function<void()> {
                return [this, done, result] {
                    --m_pickersRunning;
                    done(result);
                };
            });
        });
    }).detach();
    // COVERAGE_EXCL_STOP
}

void App::pickAndOpenRepository()
{
    pickFolder("Open repository", [this](const std::string& path) {
        if (!path.empty())
            openRepository(path);
    });
}

void App::showError(const std::string& title, const std::string& message)
{
    m_errorTitle = title;
    m_errorMessage = message;
    spdlog::warn("{}: {}", title, message);
    Form f;
    f.title = title.empty() ? std::string("Error") : title;
    f.message = message;
    f.icon = ICON_MS_ERROR;
    f.buttons.push_back({"OK", {}});
    f.buttons.push_back({"Copy message", [message](Form&) { ImGui::SetClipboardText(message.c_str()); }});
    m_dialogs.open(std::move(f));
}

void App::notify(Notice level, const std::string& title, const std::string& message)
{
    if (level == Notice::Warning) {
        m_errorTitle = title;
        m_errorMessage = message;
        spdlog::warn("{}: {}", title, message);
    } else {
        spdlog::info("{}: {}", title, message);
    }
    // The same notice again replaces the older one instead of stacking up.
    std::erase_if(m_toasts, [&](const Toast& t) { return t.title == title && t.message == message; });
    m_toasts.push_back(Toast{m_nextToast++, level, title, message, 0.0f});
    if (m_toasts.size() > 5)
        m_toasts.erase(m_toasts.begin());
}

void App::clearError()
{
    m_errorTitle.clear();
    m_errorMessage.clear();
    m_toasts.clear();
}

void App::resetLayout() { m_layoutPending = true; }

void App::openDropped(const std::vector<std::string>& paths)
{
    std::vector<fs::path> folders;
    for (const auto& p : paths) {
        std::error_code ec;
        fs::path path = fs::absolute(fs::path(p), ec).lexically_normal();
        if (!path.has_filename())
            path = path.parent_path(); // a trailing separator
        if (fs::is_directory(path, ec))
            folders.push_back(path);
    }
    if (folders.empty())
        return;
    // A repository's top: a .git entry (a work tree), or HEAD and objects (a bare repository).
    auto isRepository = [](const fs::path& dir) {
        std::error_code ec;
        return fs::exists(dir / ".git", ec) || (fs::exists(dir / "HEAD", ec) && fs::is_directory(dir / "objects", ec));
    };
    // A linked worktree: its .git is a file "gitdir: <dir>" and <dir> has a commondir file. A submodule or a
    // --separate-git-dir repository has the file too, but no commondir. The main repository stands for a
    // linked worktree in the permanent list (GG-15), and frame() adds it once the session has a snapshot.
    auto isLinkedWorktree = [](const fs::path& dir) {
        std::error_code ec;
        if (!fs::is_regular_file(dir / ".git", ec))
            return false;
        std::ifstream in(dir / ".git");
        std::string line;
        if (!std::getline(in, line) || line.rfind("gitdir:", 0) != 0)
            return false;
        const size_t start = line.find_first_not_of(" \t", 7);
        const size_t end = line.find_last_not_of(" \t\r\n");
        if (start == std::string::npos || end < start)
            return false;
        fs::path gitDir = fs::path(line.substr(start, end - start + 1));
        if (gitDir.is_relative())
            gitDir = dir / gitDir;
        return fs::exists(gitDir / "commondir", ec);
    };
    // Last first, so the list reads in the dropped order below the one that opens.
    for (auto it = folders.rbegin(); it != folders.rend(); ++it)
        if (isRepository(*it))
            m_settings.addRecent(it->string());
    // The permanent list appends, so it takes them in the dropped order.
    for (const auto& folder : folders)
        if (isRepository(folder) && !isLinkedWorktree(folder))
            m_settings.addRepository(folder.string());
    requestSummaries();
    openRepository(folders.front());
}

void App::frame()
{
    m_io.pump();
    for (const auto& drop : m_platform.takeDrops())
        openDropped(drop);
    auto posted = std::move(m_posted);
    m_posted.clear();
    for (auto& fn : posted)
        fn();
    pumpSummaries();
    pumpWorktrees();
    // Sessions being closed are destroyed once their engines have no running work.
    // Nobody pumps them, so drop their events here: a late event must not keep a session alive.
    std::erase_if(m_closing, [](const std::unique_ptr<Session>& s) {
        s->discardEvents();
        return s->idle();
    });

    if (m_session) {
        m_session->engine().setWindowState(m_platform.minimized() ? core::WindowState::Minimized
                : m_platform.focused()                              ? core::WindowState::Focused
                                                                    : core::WindowState::Unfocused);
        m_session->pump();
        if (m_session->failed()) {
            // No closeAll here: the failure dialog is open already, and a failed session never opened.
            m_session->retire();
            m_closing.push_back(std::move(m_session));
        } else if (m_session->opened()) {
            if (m_recordedRecent != m_session->path().string()) {
                m_recordedRecent = m_session->path().string();
                m_settings.addRecent(m_recordedRecent);
            }
            // The repository list gets the main repository when the session shows a linked worktree (GG-15), so
            // it waits for the first snapshot; a worktree entry that is in the list already stays.
            if (m_recordedRepository != m_session->path().string()) {
                const std::string listPath = m_session->repositoryListPath();
                if (!listPath.empty()) {
                    m_recordedRepository = m_session->path().string();
                    // A submodule stays out of the repository list; it is in the recent list only (GG-26).
                    // An entry that is in the list already stays.
                    if (!isSubmoduleWorkTree(m_session->path())) {
                        m_settings.addRepository(listPath);
                        if (listPath != currentRepoKey())
                            requestSummaries();
                    }
                }
            }
        }
    }
    updateLiveSummary();
    if (!m_session || !m_session->opened()) {
        m_recordedRecent.clear(); // reopening the same repository moves it to the front again
        m_recordedRepository.clear();
    }

    pumpAskpass();
    pumpSequenceEditor();
    pumpClone();
    handleMenuBarKey();
    handleShortcuts();
    drawMenuBar();
    drawToolbar();
    if (m_session && m_session->opened())
        drawDockHost();
    else
        drawWelcome();
    if (m_showSettings)
        drawSettingsWindow();
    m_dialogs.draw();
    drawToasts();
    handleZoomWheel(); // last: every window above has had the chance to take the wheel
    saveIniIfNeeded();
    updateTitle();
    snapshotNavToggle();
    trackScrolling();
}

void App::updateTitle()
{
    const std::string title = (m_session && m_session->opened()) ? m_session->displayName() + " \xe2\x80\x94 ggui" : "ggui";
    if (title != m_title) {
        m_title = title;
        m_platform.setTitle(title);
    }
}

void App::saveIniIfNeeded()
{
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantSaveIniSettings && m_iniApplied) {
        size_t size = 0;
        const char* ini = ImGui::SaveIniSettingsToMemory(&size);
        m_settings.saveIni(std::string(ini, size));
        io.WantSaveIniSettings = false;
    }
}





void App::drawToasts()
{
    constexpr float kLifetime[] = {6.0f, 12.0f}; // info, warning
    // A toast fades and expires with time, not with input.
    if (!m_toasts.empty())
        requestAnimation();
    const Palette& p = theme().palette();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = ImGui::GetFontSize();
    float bottom = vp->WorkPos.y + vp->WorkSize.y - margin;
    std::vector<std::uint64_t> closed;
    // Newest at the bottom, older ones stacked above.
    for (auto it = m_toasts.rbegin(); it != m_toasts.rend(); ++it) {
        Toast& t = *it;
        const float life = kLifetime[static_cast<int>(t.level)];
        const float alpha = std::clamp((life - t.age) / 0.5f, 0.0f, 1.0f);
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - margin, bottom), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        ImGui::SetNextWindowBgAlpha(0.95f * alpha);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::max(alpha, 0.05f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ImGui::GetFontSize() * 0.3f);
        const std::string name = "##toast_" + std::to_string(t.id);
        ImGui::Begin(name.c_str(), nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings
                | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking
                | ImGuiWindowFlags_NoMove);
        const ImU32 accent = t.level == Notice::Warning ? p.warning : p.lanes[0];
        ImGui::PushStyleColor(ImGuiCol_Text, accent);
        ImGui::TextUnformatted(t.level == Notice::Warning ? ICON_MS_WARNING : ICON_MS_INFO);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextUnformatted(t.title.c_str());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 28);
        ImGui::TextDisabled("%s", t.message.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        ImGui::SameLine();
        if (ImGui::SmallButton(ICON_MS_CLOSE "###toast_close"))
            closed.push_back(t.id);
        if (ImGui::BeginPopupContextWindow("##toast_menu")) {
            if (menuItem(ICON_MS_CONTENT_COPY, "Copy message"))
                ImGui::SetClipboardText((t.title + ": " + t.message).c_str());
            ImGui::EndPopup();
        }
        const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByPopup);
        bottom -= ImGui::GetWindowHeight() + margin * 0.5f;
        ImGui::End();
        ImGui::PopStyleVar(2);
        if (!hovered)
            t.age += ImGui::GetIO().DeltaTime;
        if (t.age >= life)
            closed.push_back(t.id);
    }
    std::erase_if(m_toasts, [&](const Toast& t) { return std::find(closed.begin(), closed.end(), t.id) != closed.end(); });
}


void App::drawDockHost()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGuiWindow* toolbar = ImGui::FindWindowByName("Toolbar###Toolbar");
    const float top = toolbar ? toolbar->Pos.y + toolbar->Size.y : vp->WorkPos.y;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x, top));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y - top));
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##DockHost", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking
            | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus);
    ImGui::PopStyleVar(3);
    const ImGuiID dockId = ImGui::GetID("##DockSpace");
    if (m_layoutPending || !ImGui::DockBuilderGetNode(dockId)) {
        m_layoutPending = false;
        ImGui::DockBuilderRemoveNode(dockId);
        ImGui::DockBuilderAddNode(dockId, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dockId, ImGui::GetContentRegionAvail());
        ImGuiID left = 0, center = 0, right = 0;
        ImGui::DockBuilderSplitNode(dockId, ImGuiDir_Left, 0.18f, &left, &center);
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.40f, &right, &center);
        ImGuiID leftUpper = 0, leftTop = 0, leftMiddle = 0, leftBottom = 0;
        ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.15f, &leftBottom, &leftUpper);
        ImGui::DockBuilderSplitNode(leftUpper, ImGuiDir_Down, 0.30f, &leftMiddle, &leftTop);
        ImGuiID rightTop = 0, rightBottom = 0;
        ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.45f, &rightTop, &rightBottom);
        ImGuiID changes = 0, info = 0;
        ImGui::DockBuilderSplitNode(rightTop, ImGuiDir_Up, 0.55f, &changes, &info);
        ImGui::DockBuilderDockWindow(panel::Branches, leftTop);
        ImGui::DockBuilderDockWindow(panel::Tags, leftTop);
        ImGui::DockBuilderDockWindow(panel::Repositories, leftMiddle);
        ImGui::DockBuilderDockWindow(panel::Remotes, leftBottom);
        ImGui::DockBuilderDockWindow(panel::Stashes, leftBottom);
        ImGui::DockBuilderDockWindow(panel::Worktrees, leftBottom);
        ImGui::DockBuilderDockWindow(panel::History, center);
        ImGui::DockBuilderDockWindow(panel::Rebase, center);
        ImGui::DockBuilderDockWindow(panel::Changes, changes);
        ImGui::DockBuilderDockWindow(panel::Info, info);
        ImGui::DockBuilderDockWindow(panel::Diff, rightBottom);
        ImGui::DockBuilderDockWindow(panel::Blame, rightBottom);
        ImGui::DockBuilderDockWindow(panel::Reflog, rightBottom);
        ImGui::DockBuilderDockWindow(panel::Operations, rightBottom);
        ImGui::DockBuilderFinish(dockId);
        auto& panels = m_settings.data().panels;
        for (const char* name : panel::All)
            panels[name] = panel::defaultVisible(name);
        m_session->focusPanel(panel::Branches);
        m_session->focusPanel(panel::Remotes);
        m_session->focusPanel(panel::Diff);
        m_session->focusPanel(panel::History);
    }
    ImGui::DockSpace(dockId, ImVec2(0, 0), ImGuiDockNodeFlags_None);
    ImGui::End();
    m_session->draw();
}


} // namespace ggui
