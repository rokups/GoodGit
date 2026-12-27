// Application shell, Welcome screen, menus, toolbar, layout and settings (§4.1).
#include "panels/ChangesPanel.hpp"
#include "panels/DiffPanel.hpp"
#include "panels/HistoryPanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "shell/Settings.hpp"
#include "shell/Theme.hpp"
#include "shell/Widgets.hpp"
#include "tests/Harness.hpp"
#include "util/Env.hpp"
#include "util/Logging.hpp"

#include <IconsMaterialSymbols.h>
#include <libgg/GitRunner.hpp>

#include <SDL3/SDL_events.h>
#include <spdlog/spdlog.h>
#include <imgui_internal.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <set>
#include <thread>

namespace ggtest {

namespace {

ImGuiDockNode* dockOf(ImGuiTestContext* ctx, const char* window)
{
    ImGuiWindow* w = ctx->GetWindowByRef(window);
    return w ? w->DockNode : nullptr;
}

bool closed(Scenario& s) { return s.session() == nullptr; }

} // namespace

GG_TEST("shell", "open by typed path, default layout, close from the menu")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.session() && s.session()->opened());
    GG_CHECK_STR_EQ(s.itemText("//###Toolbar/###tb_branch"), "main");
    // Default dock layout: Branches|Tags, Repositories, Remotes|Stashes|Worktrees, History, Changes,
    // Change information, Diff (Blame, Reflog and Operations join it when shown; hidden at first).
    ctx->Yield(3);
    for (const char* hidden : {"Blame", "Reflog", "Operations"}) {
        ImGuiWindow* w = ImGui::FindWindowByName(hidden);
        GG_CHECK(w == nullptr || !w->Active);
    }
    for (const char* hidden : {"Blame", "Reflog", "Operations"})
        s.showPanel(hidden);
    ctx->Yield(3);
    ImGuiDockNode* branches = dockOf(ctx, "//Branches");
    GG_CHECK(branches != nullptr);
    GG_CHECK(branches == dockOf(ctx, "//Tags"));
    ImGuiDockNode* repositories = dockOf(ctx, "//Repositories");
    GG_CHECK(repositories != nullptr && repositories != branches);
    GG_CHECK(dockOf(ctx, "//Worktrees") == dockOf(ctx, "//Remotes"));
    GG_CHECK(dockOf(ctx, "//Worktrees") == dockOf(ctx, "//Stashes"));
    // Tabs in that node: Remotes, Stashes, Worktrees.
    if (ImGuiDockNode* node = dockOf(ctx, "//Remotes"); node && node->TabBar) {
        std::vector<std::string> tabs;
        for (const ImGuiTabItem& tab : node->TabBar->Tabs)
            if (tab.Window)
                tabs.emplace_back(tab.Window->Name);
        GG_CHECK(tabs == (std::vector<std::string>{"Remotes", "Stashes", "Worktrees"}));
    } else {
        GG_CHECK(false && "no tab bar for Remotes");
    }
    GG_CHECK(dockOf(ctx, "//Diff") == dockOf(ctx, "//Blame"));
    GG_CHECK(dockOf(ctx, "//Diff") == dockOf(ctx, "//Reflog"));
    GG_CHECK(dockOf(ctx, "//Diff") == dockOf(ctx, "//Operations"));
    GG_CHECK(dockOf(ctx, "//History") != nullptr && dockOf(ctx, "//History") != branches);
    GG_CHECK(dockOf(ctx, "//Changes") != dockOf(ctx, "//Change information"));
    ImGuiWindow* history = ctx->GetWindowByRef("//History");
    ImGuiWindow* changes = ctx->GetWindowByRef("//Changes");
    ImGuiWindow* left = ctx->GetWindowByRef("//Branches");
    GG_REQUIRE(history && changes && left);
    GG_CHECK(left->Pos.x < history->Pos.x && history->Pos.x < changes->Pos.x);
    // Repositories sit below Branches|Tags and take about 30 % of the column above Remotes|Stashes|Worktrees,
    // which take about 15 % of the left column.
    ImGuiDockNode* remotes = dockOf(ctx, "//Remotes");
    GG_REQUIRE(branches && repositories && remotes);
    GG_CHECK(repositories->Pos.y > branches->Pos.y && remotes->Pos.y > repositories->Pos.y);
    const float column = branches->Size.y + repositories->Size.y + remotes->Size.y;
    const float share = remotes->Size.y / column;
    GG_CHECK(share > 0.12f && share < 0.18f);
    const float middle = repositories->Size.y / (branches->Size.y + repositories->Size.y);
    GG_CHECK(middle > 0.25f && middle < 0.35f);

    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_CHECK(s.waitUntil([&] { return closed(s); }));
    GG_CHECK(s.itemExists("//Welcome/##welcome_path"));
}

GG_TEST("shell", "folders dropped on the window: the first opens, the repositories among them join the recent list")
{
    const fs::path first = s.fixture(Recipe::Linear, "first");
    const fs::path second = s.fixture(Recipe::Merges, "second");
    const fs::path plain = s.path("plain-folder");
    fs::create_directories(plain);
    s.write(s.root(), "a-file.txt", "not a folder\n");
    s.track(first);
    s.track(second);
    // One drop as SDL delivers it: BEGIN, a FILE per path, COMPLETE. The paths must outlive the
    // frames that poll the events.
    std::vector<std::string> paths;
    auto drop = [&](std::vector<std::string> dropped) {
        paths = std::move(dropped);
        SDL_Event ev{};
        ev.type = SDL_EVENT_DROP_BEGIN;
        SDL_PushEvent(&ev);
        for (const auto& p : paths) {
            SDL_Event file{};
            file.type = SDL_EVENT_DROP_FILE;
            file.drop.data = p.c_str();
            SDL_PushEvent(&file);
        }
        SDL_Event done{};
        done.type = SDL_EVENT_DROP_COMPLETE;
        SDL_PushEvent(&done);
        ctx->Yield(3);
    };
    drop({first.string(), plain.string(), second.string(), (s.root() / "a-file.txt").string()});
    GG_CHECK(s.waitUntil([&] { return s.session() && s.session()->opened(); }));
    GG_CHECK(fs::equivalent(s.session()->path(), first));
    s.settle();
    const auto& recent = s.app.settings().data().recent;
    GG_REQUIRE(recent.size() >= 2);
    GG_CHECK(fs::equivalent(recent[0], first));
    GG_CHECK(fs::equivalent(recent[1], second));
    for (const auto& r : recent)
        GG_CHECK(!fs::equivalent(r, plain));
    // The permanent list has the repositories too, in the dropped order.
    const auto& repos = s.app.settings().data().repositories;
    const auto listed = [&](const fs::path& p) {
        return std::find_if(repos.begin(), repos.end(), [&](const ggui::RepoEntry& e) { return fs::equivalent(e.path, p); });
    };
    GG_REQUIRE(listed(first) != repos.end() && listed(second) != repos.end());
    GG_CHECK(listed(first) < listed(second));
    GG_CHECK(listed(plain) == repos.end());
    // One folder: it opens.
    drop({second.string()});
    GG_CHECK(s.waitUntil([&] { return s.session() && s.session()->opened() && fs::equivalent(s.session()->path(), second); }));
    s.settle();
    GG_CHECK(fs::equivalent(s.app.settings().data().recent.front(), second));
}


GG_TEST("shell", "folders dropped on the window: a linked worktree lists its main repository, not itself")
{
    s.app.settings().data().repositories.clear();
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    const fs::path wt1 = s.root() / (repo.filename().string() + "-wt1");
    std::vector<std::string> paths{wt1.string()};
    SDL_Event begin{};
    begin.type = SDL_EVENT_DROP_BEGIN;
    SDL_PushEvent(&begin);
    SDL_Event file{};
    file.type = SDL_EVENT_DROP_FILE;
    file.drop.data = paths.front().c_str();
    SDL_PushEvent(&file);
    SDL_Event done{};
    done.type = SDL_EVENT_DROP_COMPLETE;
    SDL_PushEvent(&done);
    ctx->Yield(3);
    GG_REQUIRE(s.waitUntil([&] { return s.session() && s.session()->opened() && fs::equivalent(s.session()->path(), wt1); }));
    GG_CHECK(s.waitUntil([&] { return !s.app.settings().data().repositories.empty(); }));
    s.settle();
    const auto& repos = s.app.settings().data().repositories;
    GG_CHECK(repos.size() == 1);
    GG_CHECK(!repos.empty() && fs::equivalent(repos.front().path, repo));
    const auto& recent = s.app.settings().data().recent;
    GG_REQUIRE(!recent.empty());
    GG_CHECK(fs::equivalent(recent.front(), wt1));
}
GG_TEST("shell", "open with the picker: Welcome, menu, Ctrl+O, toolbar")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.track(repo);
    ggui::setEnv("GGUI_TEST_PICK_PATH", repo.string());
    auto reopen = [&](const std::function<void()>& action) {
        action();
        const bool ok = s.waitUntil([&] { return s.session() && s.session()->opened(); });
        GG_CHECK(ok);
        s.waitIdle();
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_W);
        GG_CHECK(s.waitUntil([&] { return closed(s); }));
    };
    reopen([&] { ctx->ItemClick("//Welcome/###welcome_open"); });
    reopen([&] { ctx->MenuClick("//##MainMenuBar/Repository/Open..."); });
    reopen([&] { ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_O); });
    // A cancelled picker opens nothing.
    ggui::unsetEnv("GGUI_TEST_PICK_PATH");
    ggui::setEnv("GGUI_TEST_PICK_CANCEL", "1");
    ScopeExit unsetCancel{[] { ggui::unsetEnv("GGUI_TEST_PICK_CANCEL"); }};
    ctx->ItemClick("//Welcome/###welcome_open");
    ctx->Yield(3);
    GG_CHECK(closed(s));
}

GG_TEST("shell", "opening shows progress and can be cancelled")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::setSlowGitLatency(std::chrono::milliseconds(5000));
    // Type the path without Enter, then use the Open button (mouse path).
    ctx->ItemClick("//Welcome/##welcome_path");
    ctx->KeyCharsReplace(repo.string().c_str());
    ctx->ItemClick("//Welcome/Open");
    GG_CHECK(s.waitUntil([&] { return s.itemExists("//Welcome/Cancel##open"); }, 15.0f));
    GG_CHECK(s.session() && s.session()->opening());
    ctx->ItemClick("//Welcome/Cancel##open");
    GG_CHECK(s.waitUntil([&] { return closed(s); }, 5.0f));
    gg::setSlowGitLatency(std::chrono::milliseconds(0));
    GG_CHECK(s.app.errorMessage().empty());
    GG_CHECK(s.waitIdle());
}

GG_TEST("shell", "a repository under a non-ASCII folder name opens and its path round-trips through settings.json (GG-59)")
{
    const std::string name = "J\xC3\xB3zef-\xC3\xBCn\xC3\xAF";
    const fs::path repo = s.fixture(Recipe::Linear, name);
    s.track(repo);
    GG_REQUIRE(s.openRepository(repo));
    s.settle();
    GG_CHECK(fs::equivalent(s.session()->path(), repo));
    GG_REQUIRE(s.waitIdle());
    const nlohmann::json stored = nlohmann::json::parse(s.read(s.root() / "prefs", "settings.json"));
    GG_REQUIRE(stored.contains("recent") && !stored["recent"].empty());
    const std::string first = stored["recent"][0].get<std::string>();
    GG_CHECK(first.find(name) != std::string::npos);
    GG_CHECK(fs::equivalent(first, repo));
}

GG_TEST("shell", "recent repositories: unique short display names")
{
    using ggui::uniqueRecentNames;
    auto text = [](const std::vector<std::string>& paths) {
        std::string out;
        for (const auto& n : uniqueRecentNames(paths))
            out += (out.empty() ? "" : ",") + n.prefix + "|" + n.base;
        return out;
    };
    GG_CHECK_STR_EQ(text({"/home/a/src/GoodGit", "/x/y/other"}), "|GoodGit,|other");
    GG_CHECK_STR_EQ(text({"/home/a/src/GoodGit/", "/x/y/other//"}), "|GoodGit,|other"); // trailing slashes
    // One level: only the colliding entries grow.
    GG_CHECK_STR_EQ(text({"/w/work/app", "/h/home/app", "/x/solo"}), "work/|app,home/|app,|solo");
    // Two levels: "a/work/app" vs "b/work/app" need the grandparent; "home/app" settles at one.
    GG_CHECK_STR_EQ(text({"/a/work/app", "/b/work/app", "/c/home/app", "/d/solo"}),
        "a/work/|app,b/work/|app,home/|app,|solo");
    // Growing can collide again with a shorter entry at the same depth.
    GG_CHECK_STR_EQ(text({"/w/app", "/x/w/app"}), "w/|app,x/w/|app");
    // Out of parents: keep the whole path; identical paths stay identical.
    GG_CHECK_STR_EQ(text({"/app", "/app"}), "|app,|app");
    GG_CHECK_STR_EQ(text({"/app", "/w/app"}), "|app,w/|app");
    GG_CHECK(uniqueRecentNames({}).empty());
}

GG_TEST("shell", "recent repositories: paths are normalised and unique, display order follows the setting")
{
    using namespace ggui;
    // Stored paths are native and absolute: on Windows "/a/b" is "<drive>:\\a\\b".
    const auto native = [](const char* p) { return fs::absolute(p).make_preferred().string(); };
    GG_CHECK_STR_EQ(normalizeRepoPath("/a/b/"), native("/a/b"));
    GG_CHECK_STR_EQ(normalizeRepoPath("/a/b//"), native("/a/b"));
    GG_CHECK_STR_EQ(normalizeRepoPath("/a/b"), native("/a/b"));
    GG_CHECK_STR_EQ(normalizeRepoPath("/"), native("/"));
    const auto unique = uniqueRepoPaths({"/a/b/", "/c/d", "/a/b", "/c/d/"});
    GG_REQUIRE(unique.size() == 2);
    GG_CHECK_STR_EQ(unique[0], native("/a/b"));
    GG_CHECK_STR_EQ(unique[1], native("/c/d"));
    // addRecent: "/a/b/" and "/a/b" are one entry, moved to the front.
    Settings& st = s.app.settings();
    st.addRecent("/a/b/");
    st.addRecent("/x/y");
    st.addRecent("/a/b");
    const auto& recent = st.data().recent;
    GG_REQUIRE(recent.size() >= 2);
    GG_CHECK_STR_EQ(recent[0], native("/a/b"));
    GG_CHECK_STR_EQ(recent[1], native("/x/y"));
    GG_CHECK_EQ(std::count(recent.begin(), recent.end(), native("/a/b")), 1);
    st.forgetRecent("/a/b");
    st.forgetRecent("/x/y");
    // Loading a settings file with repeats keeps the most recent occurrence; the order persists.
    SettingsData d = fromJson(nlohmann::json::parse(
        R"({"recent":["/a/b/","/c/d","/a/b","/c/d/"],"recentOrder":"alphabetical"})"));
    GG_REQUIRE(d.recent.size() == 2);
    GG_CHECK_STR_EQ(d.recent[0], native("/a/b"));
    GG_CHECK(d.recentOrder == RecentOrder::Alphabetical);
    GG_CHECK_STR_EQ(toJson(d)["recentOrder"].get<std::string>(), "alphabetical");
    GG_CHECK(fromJson(toJson(SettingsData{})).recentOrder == RecentOrder::MostRecent);
    // Display order: as stored, or by unique name as shown (case-insensitive): "a/app", "Alpha",
    // "b/app", "zeta".
    const std::vector<std::string> paths{"/w/zeta", "/x/Alpha", "/b/app", "/a/app"};
    GG_CHECK((recentDisplayOrder(paths, RecentOrder::MostRecent) == std::vector<size_t>{0, 1, 2, 3}));
    GG_CHECK((recentDisplayOrder(paths, RecentOrder::Alphabetical) == std::vector<size_t>{3, 1, 2, 0}));
}

GG_TEST("shell", "permanent repositories: add, remove and alias")
{
    using namespace ggui;
    const auto native = [](const char* p) { return fs::absolute(p).make_preferred().string(); };
    Settings& st = s.app.settings();
    st.data().repositories.clear();
    st.data().recent.clear();
    // "/a/b/" and "/a/b" are one entry; the order is the order added.
    st.addRepository("/a/b/");
    st.addRepository("/x/y");
    st.addRepository("/a/b");
    const auto& repos = st.data().repositories;
    GG_REQUIRE(repos.size() == 2);
    GG_CHECK_STR_EQ(repos[0].path, native("/a/b"));
    GG_CHECK_STR_EQ(repos[1].path, native("/x/y"));
    GG_CHECK(repos[0].alias.empty());
    // An alias is normalised; an empty result removes it; an unknown path changes nothing.
    st.setAlias("/a/b/", " work // app/ ");
    GG_CHECK_STR_EQ(repos[0].alias, "work/app");
    st.setAlias("/unknown", "zzz");
    GG_CHECK(repos.size() == 2);
    GG_CHECK(repos[1].alias.empty());
    st.setAlias("/a/b", " / ");
    GG_CHECK(repos[0].alias.empty());
    st.setAlias("/a/b", "kept");
    st.addRepository("/a/b"); // existing: the alias stays
    GG_CHECK_STR_EQ(repos[0].alias, "kept");
    st.removeRepository("/x/y");
    GG_REQUIRE(repos.size() == 1);
    GG_CHECK_STR_EQ(repos[0].path, native("/a/b"));
    st.removeRepository("/not/listed");
    GG_CHECK(repos.size() == 1);
    st.removeRepository("/a/b");
    GG_CHECK(repos.empty());
    // No limit for either list.
    for (int i = 0; i < 30; ++i) {
        st.addRecent("/many/r" + std::to_string(i));
        st.addRepository("/many/r" + std::to_string(i));
    }
    GG_CHECK_EQ(st.data().repositories.size(), size_t(30));
    GG_CHECK_EQ(st.data().recent.size(), size_t(30));
    st.data().repositories.clear();
    st.data().recent.clear();
}

GG_TEST("shell", "permanent repositories: normalizeAlias")
{
    using ggui::normalizeAlias;
    GG_CHECK_STR_EQ(normalizeAlias(" a//b/ "), "a/b");
    GG_CHECK_STR_EQ(normalizeAlias("/"), "");
    GG_CHECK_STR_EQ(normalizeAlias(""), "");
    GG_CHECK_STR_EQ(normalizeAlias("   "), "");
    GG_CHECK_STR_EQ(normalizeAlias("a"), "a");
    GG_CHECK_STR_EQ(normalizeAlias("/a/b/"), "a/b");
    GG_CHECK_STR_EQ(normalizeAlias(" a / b "), "a/b");
    GG_CHECK_STR_EQ(normalizeAlias("a/ /b"), "a/b");
    GG_CHECK_STR_EQ(normalizeAlias("my app"), "my app");
}

GG_TEST("shell", "repository state: JSON round trip and loading")
{
    using namespace ggui;
    SettingsData d;
    d.repoState["/a/.git"].hiddenRefs = {"refs/heads/x", "refs/tags/v1"};
    d.repoState["/a/.git"].worktreeHidden["main"] = {"refs/heads/y"};
    d.repoState["/a/.git"].worktreeHidden["wt"] = {}; // an entry with no names: "show all"
    d.repoState["/b/.git"] = {}; // empty: not written
    const nlohmann::json j = toJson(d);
    GG_REQUIRE(j["repoState"].is_object());
    GG_CHECK_EQ(j["repoState"].size(), size_t{1});
    const SettingsData back = fromJson(j);
    GG_REQUIRE(back.repoState.count("/a/.git") == 1);
    GG_CHECK(back.repoState.at("/a/.git").hiddenRefs == std::vector<std::string>({"refs/heads/x", "refs/tags/v1"}));
    GG_CHECK(back.repoState.at("/a/.git").worktreeHidden.size() == size_t{2});
    GG_CHECK(back.repoState.at("/a/.git").worktreeHidden.at("main") == std::vector<std::string>({"refs/heads/y"}));
    GG_CHECK(back.repoState.at("/a/.git").worktreeHidden.at("wt").empty());
    GG_CHECK(j["repoState"]["/a/.git"]["worktreeHidden"]["wt"] == nlohmann::json::array());
    // An entry that has only an empty worktreeHidden entry is not empty; wrong types and empty ids are skipped.
    const SettingsData wt = fromJson(nlohmann::json::parse(
        R"({"repoState":{"/p":{"worktreeHidden":{"a":[],"":["x"],"b":"no","c":[1,"refs/heads/q","refs/heads/q"]}},"/q":{"worktreeHidden":[]}}})"));
    GG_REQUIRE(wt.repoState.size() == 1);
    GG_CHECK(wt.repoState.at("/p").worktreeHidden.size() == size_t{2});
    GG_CHECK(wt.repoState.at("/p").worktreeHidden.at("a").empty());
    GG_CHECK(wt.repoState.at("/p").worktreeHidden.at("c") == std::vector<std::string>({"refs/heads/q"}));
    // A file from before the key, and malformed entries, load fine.
    GG_CHECK(fromJson(nlohmann::json::parse(R"({"recent":[]})")).repoState.empty());
    GG_CHECK(fromJson(nlohmann::json::parse(R"({"repoState":[1,2]})")).repoState.empty());
    const SettingsData bad = fromJson(nlohmann::json::parse(
        R"({"repoState":{"/x":3,"/y":{"hiddenRefs":"no"},"/z":{"hiddenRefs":[1,"refs/heads/b","","refs/heads/a","refs/heads/b"]},"/w":{}}})"));
    GG_REQUIRE(bad.repoState.size() == 1);
    GG_CHECK(bad.repoState.at("/z").hiddenRefs == std::vector<std::string>({"refs/heads/a", "refs/heads/b"}));
    // The key is the common directory without a trailing separator.
    GG_CHECK_STR_EQ(repoStateKey(""), "");
    GG_CHECK_STR_EQ(repoStateKey(s.root() / "r" / ".git" / ""), repoStateKey(s.root() / "r" / ".git"));
}

GG_TEST("shell", "repository state: an older save does not undo a newer change in memory")
{
    using namespace ggui;
    // A Settings of its own, on its own I/O thread and directory.
    const fs::path dir = s.root() / "prefs-state";
    fs::create_directories(dir);
    AsyncIo io;
    Settings settings(io);
    setEnv("GGUI_PREF_PATH", dir.string());
    settings.load(nullptr);
    setEnv("GGUI_PREF_PATH", (s.root() / "prefs").string());
    io.flush();
    io.pump();
    GG_REQUIRE(settings.loaded());
    // Hide X (save 1), then hold the I/O thread so that save 2 (show X) is not finished yet.
    settings.setHiddenRefs("k", "main", {"refs/heads/x"});
    std::atomic<bool> holding{false}, release{false};
    io.post([&]() -> std::function<void()> {
        holding = true;
        while (!release)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return {};
    });
    settings.setHiddenRefs("k", "main", {});
    while (!holding)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    io.pump(); // save 1 finishes: its file has X, but save 2 is on its way
    GG_CHECK(settings.hiddenRefs("k", "main").empty());
    // Hide X again: a change, so a save.
    settings.setHiddenRefs("k", "main", {"refs/heads/x"});
    release = true;
    io.flush();
    io.pump();
    GG_CHECK(settings.hiddenRefs("k", "main") == std::set<std::string>({"refs/heads/x"}));
    const nlohmann::json stored = nlohmann::json::parse(s.read(dir, "settings.json"));
    GG_CHECK(stored["repoState"]["k"]["worktreeHidden"]["main"] == nlohmann::json({"refs/heads/x"}));
}

namespace {

// Loads settings.json from `dir` with a Settings of its own; `save` writes the file again after the load.
ggui::SettingsData loadSettingsFrom(const fs::path& dir, const fs::path& restoreDir, bool save)
{
    using namespace ggui;
    AsyncIo io;
    Settings settings(io);
    // GGUI_PREF_PATH works here because load() reads prefDir() synchronously, before it posts the job.
    setEnv("GGUI_PREF_PATH", dir.string());
    settings.load(nullptr);
    setEnv("GGUI_PREF_PATH", restoreDir.string());
    io.flush();
    io.pump();
    if (save) {
        settings.save();
        io.flush();
        io.pump();
    }
    return settings.data();
}

} // namespace

GG_TEST("shell", "settings load: a wrong-typed key does not lose the other keys")
{
    using namespace ggui;
    const fs::path dir = s.root() / "prefs-badkey";
    fs::create_directories(dir);
    const std::string original = R"({"uiScale":"big","theme":3,"historyBadgePrefix":"x","recentOrder":[],"nothingStaged":7,)"
                                 R"("submodulesAutoInit":"yes","repositories":[{"path":"/a/b","alias":"work/app"}],)"
                                 R"("recent":["/a/b"],"repoState":{"/k":{"hiddenRefs":["refs/heads/x"]}}})";
    std::ofstream(dir / "settings.json", std::ios::binary) << original;
    const SettingsData d = loadSettingsFrom(dir, s.root() / "prefs", true);
    GG_CHECK_EQ(d.uiScale, 1.0f);
    GG_CHECK(d.theme == Theme::Dark);
    GG_CHECK_EQ(d.historyBadgePrefix, 12);
    GG_CHECK(d.recentOrder == RecentOrder::MostRecent);
    GG_CHECK(d.nothingStaged == NothingStaged::Ask);
    GG_CHECK(!d.submodulesAutoInit);
    GG_REQUIRE(d.repositories.size() == 1);
    GG_CHECK_STR_EQ(d.repositories[0].alias, "work/app");
    GG_CHECK_EQ(d.recent.size(), size_t{1});
    GG_REQUIRE(d.repoState.count("/k") == 1);
    // The wrong-typed values are lost on the next save, so the old file is kept in a backup.
    GG_CHECK(!d.loadWarning.empty());
    GG_CHECK_STR_EQ(s.read(dir, "settings.json.bak"), original);
    // The saved file still has the lists.
    const nlohmann::json stored = nlohmann::json::parse(s.read(dir, "settings.json"));
    GG_CHECK_EQ(stored["repositories"].size(), size_t{1});
    GG_CHECK(stored["repoState"]["/k"]["hiddenRefs"] == nlohmann::json({"refs/heads/x"}));
    // Each wrong-typed key sets the flag.
    for (const char* json : {R"({"uiScale":"x"})", R"({"theme":1})", R"({"historyShowStashes":"no"})", R"({"panels":[]})",
             R"({"panels":{"a":1}})", R"({"diff":3})", R"({"diff":{"context":"x"}})", R"({"window":[]})",
             R"({"window":{"x":true}})", R"({"recent":"x"})", R"({"repoState":[1]})"}) {
        bool skipped = false;
        fromJson(nlohmann::json::parse(json), &skipped);
        GG_CHECK(skipped);
    }
    // A good value next to a bad one is kept.
    const SettingsData mixed = fromJson(nlohmann::json::parse(R"({"uiScale":"big","theme":"light","window":{"x":"a","y":5}})"));
    GG_CHECK(mixed.theme == Theme::Light);
    GG_CHECK_EQ(mixed.windowX, -1);
    GG_CHECK_EQ(mixed.windowY, 5);
}

GG_TEST("shell", "settings load: an unreadable file is copied to settings.json.bak")
{
    using namespace ggui;
    const fs::path dir = s.root() / "prefs-corrupt";
    fs::create_directories(dir);
    const std::string original = R"({"repositories":[{"path":"/a/b"}],)"; // cut off
    std::ofstream(dir / "settings.json", std::ios::binary) << original;
    std::ofstream(dir / "settings.json.bak", std::ios::binary) << "older backup";
    const SettingsData d = loadSettingsFrom(dir, s.root() / "prefs", true);
    GG_CHECK(!d.loadWarning.empty());
    GG_CHECK_STR_EQ(s.read(dir, "settings.json.bak"), original); // the older backup is replaced
    // The save wrote a new settings.json; the backup is not touched.
    GG_CHECK(s.read(dir, "settings.json") != original);
    GG_CHECK_STR_EQ(s.read(dir, "settings.json.bak"), original);
    // A JSON value that is not an object is unreadable as well.
    const fs::path dir2 = s.root() / "prefs-array";
    fs::create_directories(dir2);
    std::ofstream(dir2 / "settings.json", std::ios::binary) << "[1,2]";
    GG_CHECK(!loadSettingsFrom(dir2, s.root() / "prefs", false).loadWarning.empty());
    GG_CHECK_STR_EQ(s.read(dir2, "settings.json.bak"), "[1,2]");
}

GG_TEST("shell", "settings load: a good file and a legacy file make no backup")
{
    using namespace ggui;
    const fs::path dir = s.root() / "prefs-good";
    fs::create_directories(dir);
    std::ofstream(dir / "settings.json", std::ios::binary)
        << R"({"uiScale":2,"historyBadgePrefix":20.0,"recent":["/a/b"],"repositories":[{"path":"/a/b"}]})";
    const SettingsData d = loadSettingsFrom(dir, s.root() / "prefs", false);
    GG_CHECK(d.loadWarning.empty());
    GG_CHECK(!fs::exists(dir / "settings.json.bak"));
    GG_CHECK_EQ(d.uiScale, 2.0f);
    GG_CHECK_EQ(d.historyBadgePrefix, 20);
    GG_CHECK_EQ(d.repositories.size(), size_t{1});
    // A legacy file has no "repositories" key.
    const fs::path legacy = s.root() / "prefs-legacy";
    fs::create_directories(legacy);
    std::ofstream(legacy / "settings.json", std::ios::binary) << R"({"recent":["/a/b"],"theme":"light"})";
    const SettingsData old = loadSettingsFrom(legacy, s.root() / "prefs", false);
    GG_CHECK(old.loadWarning.empty());
    GG_CHECK(!fs::exists(legacy / "settings.json.bak"));
    GG_CHECK_EQ(old.repositories.size(), size_t{1});
    // A missing file and an empty file are "no file".
    const fs::path none = s.root() / "prefs-empty";
    fs::create_directories(none);
    std::ofstream(none / "settings.json", std::ios::binary).flush();
    GG_CHECK(loadSettingsFrom(none, s.root() / "prefs", false).loadWarning.empty());
    GG_CHECK(!fs::exists(none / "settings.json.bak"));
}

GG_TEST("shell", "settings load: a failed backup stops the save")
{
    using namespace ggui;
    const fs::path dir = s.root() / "prefs-nobackup";
    fs::create_directories(dir / "settings.json.bak"); // a directory: the copy to this name fails
    const std::string original = R"({"uiScale":"big","recent":["/a/b"]})";
    std::ofstream(dir / "settings.json", std::ios::binary) << original;
    const SettingsData d = loadSettingsFrom(dir, s.root() / "prefs", true);
    GG_CHECK(!d.loadWarning.empty());
    GG_CHECK_STR_EQ(s.read(dir, "settings.json"), original);
}

GG_TEST("shell", "settings load: skipped entries give a backup and a warning")
{
    using namespace ggui;
    bool skipped = false;
    const SettingsData d = fromJson(nlohmann::json::parse(
        R"({"recent":["/a/b",4],"repositories":[{"path":"/a/b"},{"alias":"x"},7,{"path":3}]})"), &skipped);
    GG_CHECK(skipped);
    GG_CHECK_EQ(d.recent.size(), size_t{1});
    GG_CHECK_EQ(d.repositories.size(), size_t{1});
    skipped = false;
    fromJson(nlohmann::json::parse(R"({"repositories":"no"})"), &skipped);
    GG_CHECK(skipped);
    skipped = false;
    fromJson(nlohmann::json::parse(R"({"recent":["/a/b"],"repositories":[{"path":"/a/b"}],"uiScale":2})"), &skipped);
    GG_CHECK(!skipped);

    const fs::path dir = s.root() / "prefs-skipped";
    fs::create_directories(dir);
    const std::string original = R"({"recent":["/a/b",4],"repositories":[{"path":"/a/b"},{"alias":"x"}]})";
    std::ofstream(dir / "settings.json", std::ios::binary) << original;
    const SettingsData loaded = loadSettingsFrom(dir, s.root() / "prefs", true);
    GG_CHECK(!loaded.loadWarning.empty());
    GG_CHECK_EQ(loaded.repositories.size(), size_t{1});
    GG_CHECK_STR_EQ(s.read(dir, "settings.json.bak"), original);
    GG_CHECK(s.read(dir, "settings.json") != original);
}

GG_TEST("shell", "permanent repositories: JSON round trip and loading")
{
    using namespace ggui;
    const auto native = [](const char* p) { return fs::absolute(p).make_preferred().string(); };
    SettingsData d;
    d.repositories = {{native("/a/b"), "work/app"}, {native("/c/d"), ""}};
    const nlohmann::json j = toJson(d);
    GG_REQUIRE(j["repositories"].is_array() && j["repositories"].size() == 2);
    GG_CHECK(j["repositories"][0].contains("alias"));
    GG_CHECK(!j["repositories"][1].contains("alias"));
    const SettingsData back = fromJson(j);
    GG_REQUIRE(back.repositories.size() == 2);
    GG_CHECK_STR_EQ(back.repositories[0].path, native("/a/b"));
    GG_CHECK_STR_EQ(back.repositories[0].alias, "work/app");
    GG_CHECK_STR_EQ(back.repositories[1].path, native("/c/d"));
    GG_CHECK(back.repositories[1].alias.empty());
    // Without the key (an old file) the list starts as the recent list; with the key it does not.
    const SettingsData old = fromJson(nlohmann::json::parse(R"({"recent":["/a/b/","/c/d","/a/b"]})"));
    GG_REQUIRE(old.repositories.size() == 2);
    GG_CHECK_STR_EQ(old.repositories[0].path, native("/a/b"));
    GG_CHECK_STR_EQ(old.repositories[1].path, native("/c/d"));
    GG_CHECK(old.repositories[0].alias.empty());
    const SettingsData empty = fromJson(nlohmann::json::parse(R"({"recent":["/a/b"],"repositories":[]})"));
    GG_CHECK(empty.repositories.empty());
    GG_CHECK(fromJson(nlohmann::json::parse(R"({"repositories":[]})")).repositories.empty());
    GG_CHECK(fromJson(nlohmann::json::parse(R"({"recent":["/a/b"],"repositories":null})")).repositories.empty());
    // Bad items are ignored; paths are normalised and unique, aliases are normalised.
    const SettingsData bad = fromJson(nlohmann::json::parse(
        R"({"recent":["/z"],"repositories":[1,"/q",null,{"alias":"x"},{"path":""},{"path":5},
            {"path":"/a/b/","alias":" w // x/ "},{"path":"/a/b","alias":"dup"},{"path":"/e/f","alias":7}]})"));
    GG_REQUIRE(bad.repositories.size() == 2);
    GG_CHECK_STR_EQ(bad.repositories[0].path, native("/a/b"));
    GG_CHECK_STR_EQ(bad.repositories[0].alias, "w/x");
    GG_CHECK_STR_EQ(bad.repositories[1].path, native("/e/f"));
    GG_CHECK(bad.repositories[1].alias.empty());
    // A settings file that is not an object gives no repositories.
    GG_CHECK(fromJson(nlohmann::json::parse("[]")).repositories.empty());
}

GG_TEST("shell", "elideStart keeps the end of a name")
{
    const std::string dots = "\xE2\x80\xA6";
    const std::string name = "some/parent/directory/with/a/long/path/to/repository-name";
    GG_CHECK_STR_EQ(ggui::elideStart(name, 1e6f), name);
    for (const float width : {40.0f, 120.0f, 250.0f}) {
        const std::string fit = ggui::elideStart(name, width);
        GG_CHECK(fit.compare(0, dots.size(), dots) == 0);
        GG_CHECK(fit.size() > dots.size() && name.compare(name.size() - (fit.size() - dots.size()), std::string::npos, fit, dots.size()) == 0);
        GG_CHECK(ImGui::CalcTextSize(fit.c_str()).x <= width);
    }
    // Cuts fall on codepoint boundaries.
    const std::string lt = "\xC4\x85\xC4\x8D\xC4\x99\xC4\x97\xC4\xAF\xC5\xA1\xC5\xB3\xC5\xAB\xC5\xBE"; // ąčęėįšųūž
    const std::string fit = ggui::elideStart(lt + lt + lt, 60.0f);
    GG_CHECK(fit.compare(0, dots.size(), dots) == 0);
    GG_CHECK(((lt + lt + lt).size() - (fit.size() - dots.size())) % 2 == 0);
    GG_CHECK(ImGui::CalcTextSize(fit.c_str()).x <= 60.0f);

}

// A short test name and short folder names: libgit2 on Windows refuses a repository whose path, with its
// longest internal file name, is longer than 260 characters, and the root folder has the test name in it.
GG_TEST("shell", "wide switcher")
{
    // A deduplicated name longer than the maximum: the combo is at the maximum, not wider.
    const std::string dir(62, 'W');
    GG_REQUIRE(ImGui::CalcTextSize(("l/" + dir + "/p").c_str()).x > ImGui::GetFontSize() * 28.0f);
    const fs::path a = s.fixture(Recipe::Linear, "l/" + dir + "/p");
    const fs::path b = s.fixture(Recipe::Linear, "r/" + dir + "/p");
    GG_REQUIRE(s.openRepository(a));
    GG_REQUIRE(s.openRepository(b));
    s.settle();
    const float em = ImGui::GetFontSize();
    const float width = ctx->ItemInfo("//###Toolbar/##tb_repo").RectFull.GetWidth();
    GG_CHECK(width > em * 24.0f);
    GG_CHECK(width <= em * 28.0f + 1.0f);
}

GG_TEST("shell", "recent repositories: toolbar switcher shows unique names; Delete forgets a hovered entry")
{
    const fs::path a = s.fixture(Recipe::Linear, "left/proj");
    const fs::path b = s.fixture(Recipe::Linear, "right/proj");
    const fs::path c = s.fixture(Recipe::Linear, "alpha");
    GG_REQUIRE(s.openRepository(a));
    GG_REQUIRE(s.openRepository(b));
    GG_REQUIRE(s.openRepository(c));
    s.settle();
    ggui::Settings& st = s.app.settings();
    GG_REQUIRE(st.data().recent.size() >= 3);
    // Most recent first: c, b, a.
    auto comboItem = [&](size_t i) { return std::string("//##Combo_00/###switch_") + std::to_string(i); };
    auto y = [&](size_t i) { return ctx->ItemInfo(comboItem(i).c_str()).RectFull.Min.y; };
    ctx->ItemClick("//###Toolbar/##tb_repo");
    ctx->Yield(2);
    GG_CHECK(s.itemLabel(comboItem(0).c_str()).find("alpha") != std::string::npos);
    GG_CHECK(s.itemLabel(comboItem(1).c_str()).find("right/proj") != std::string::npos);
    GG_CHECK(s.itemLabel(comboItem(2).c_str()).find("left/proj") != std::string::npos);
    GG_CHECK(y(0) < y(1) && y(1) < y(2));
    s.screenshot("recent-switcher");
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->Yield(2);

    // Alphabetical: alpha, left/proj, right/proj (storage indices 0, 2, 1).
    st.data().recentOrder = ggui::RecentOrder::Alphabetical;
    ctx->ItemClick("//###Toolbar/##tb_repo");
    ctx->Yield(2);
    GG_CHECK(y(0) < y(2) && y(2) < y(1));
    // Delete on the current repository (alpha) does nothing.
    ctx->MouseMove(comboItem(0).c_str());
    ctx->KeyPress(ImGuiKey_Delete);
    ctx->Yield(2);
    GG_CHECK_EQ(st.data().recent.size(), size_t(3));
    // Delete on a hovered other entry forgets it.
    ctx->MouseMove(comboItem(2).c_str());
    ctx->KeyPress(ImGuiKey_Delete);
    GG_CHECK(s.waitUntil([&] { return st.data().recent.size() == 2; }, 5.0f));
    for (const auto& r : st.data().recent)
        GG_CHECK(!fs::equivalent(r, a));
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->Yield(2);

    // The Recent menu: same rule.
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    const std::string menu = "//###Menu_01";
    ctx->MouseMove((menu + "/###recent_menu_0").c_str()); // current repository
    ctx->KeyPress(ImGuiKey_Delete);
    ctx->Yield(2);
    GG_CHECK_EQ(st.data().recent.size(), size_t(2));
    ctx->MouseMove((menu + "/###recent_menu_1").c_str());
    ctx->KeyPress(ImGuiKey_Delete);
    GG_CHECK(s.waitUntil([&] { return st.data().recent.size() == 1; }, 5.0f));
    GG_CHECK(fs::equivalent(st.data().recent.front(), c));
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->Yield(2);
    st.data().recentOrder = ggui::RecentOrder::MostRecent;
    // The Welcome list: hovering a row (no keyboard focus) and pressing Delete.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_W);
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    ctx->Yield(2);
    ctx->MouseMove("//Welcome/recent_0/###row");
    ctx->KeyPress(ImGuiKey_Delete);
    GG_CHECK(s.waitUntil([&] { return st.data().recent.empty(); }, 5.0f));
}

GG_TEST("shell", "recent repositories: Welcome list, Recent menu, switcher")
{
    const fs::path remote = s.fixture(Recipe::WithRemote);
    const fs::path linear = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(remote));
    GG_REQUIRE(s.openRepository(linear));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitIdle());
    // Most recent first, with branch, upstream and ahead/behind.
    const auto names = ggui::uniqueRecentNames(s.app.settings().data().recent);
    GG_CHECK(names[0].base == linear.filename().string());
    GG_CHECK(names[1].base == remote.filename().string());
    GG_CHECK_STR_EQ(s.app.recentRowText(0), names[0].text() + "  \xe2\x80\x94  main");
    GG_CHECK_STR_EQ(s.app.recentRowText(1),
        names[1].text() + "  \xe2\x80\x94  main@origin " ICON_MS_ARROW_UPWARD_ALT "1 " ICON_MS_ARROW_DOWNWARD_ALT "1");

    // Click a recent entry.
    ctx->ItemClick("//Welcome/recent_1/###row");
    GG_CHECK(s.waitUntil([&] { return s.session() && s.session()->opened() && s.session()->path() == remote; }));
    s.waitIdle();

    // Toolbar switcher: back to the other repository.
    ctx->ItemClick("//###Toolbar/##tb_repo");
    ctx->ItemClick("//##Combo_00/###switch_1"); // the rows are in a child window: the focused window is not the popup
    GG_CHECK(s.waitUntil([&] { return s.session() && s.session()->opened() && s.session()->path() == linear; }));
    s.waitIdle();

    // Repository ▸ Recent ▸ with a filter.
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    const std::string menu = "//###Menu_01"; // submenu windows are "<label>###Menu_<depth>"
    ctx->ItemInputValue((menu + "/##recent_filter").c_str(), "-with-remote");
    ctx->Yield(2);
    GG_CHECK(ctx->ItemExists((menu + "/###recent_menu_0").c_str()));
    GG_CHECK(!ctx->ItemExists((menu + "/###recent_menu_1").c_str()));
    ctx->ItemInputValue((menu + "/##recent_filter").c_str(), "with-remote");
    ctx->Yield(2);
    GG_CHECK(!ctx->ItemExists((menu + "/###recent_menu_0").c_str()));
    ctx->ItemClick((menu + "/###recent_menu_1").c_str());
    GG_CHECK(s.waitUntil([&] { return s.session() && s.session()->opened() && s.session()->path() == remote; }));
    s.waitIdle();

    // Delete forgets the focused entry.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_W);
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    ctx->Yield(2);
    const size_t before = s.app.settings().data().recent.size();
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->NavMoveTo("//Welcome/recent_1/###row");
    ctx->KeyPress(ImGuiKey_Delete);
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    GG_CHECK(s.waitUntil([&] { return s.app.settings().data().recent.size() == before - 1; }, 5.0f));
    // The context menu can forget an entry too.
    s.contextMenu("//Welcome/recent_0/###row", "Forget");
    GG_CHECK(s.waitUntil([&] { return s.app.settings().data().recent.size() == before - 2; }, 5.0f));
}

GG_TEST("shell", "errors open a popup; warnings are corner notifications")
{
    const fs::path notRepo = s.path("not-a-repo");
    fs::create_directories(notRepo);
    ctx->ItemInputValue("//Welcome/##welcome_path", notRepo.string().c_str());
    GG_CHECK(s.waitUntil([&] { return !s.app.errorMessage().empty(); }));
    GG_CHECK(s.app.errorTitle().find("Cannot open") != std::string::npos);
    // An error popup with the message, Copy message and OK.
    const std::string title = s.app.errorTitle();
    GG_REQUIRE(s.dialogOpen(title.c_str()));
    GG_CHECK(s.app.dialogs().current()->message == s.app.errorMessage());
    s.dialogButton(title.c_str(), "Copy message");
    GG_CHECK_STR_EQ(s.clipboard(), s.app.errorMessage());
    ctx->ItemInputValue("//Welcome/##welcome_path", notRepo.string().c_str());
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.dialogs().current() == nullptr);
    GG_CHECK(s.waitIdle());

    // Warnings: a toast in the corner, closed with its button or fading out on its own.
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    s.app.clearError();
    s.app.notify(ggui::App::Notice::Warning, "Test warning", "Something minor happened");
    ctx->Yield(2);
    GG_REQUIRE(s.app.toasts().size() == 1);
    const std::string toast = "//##toast_" + std::to_string(s.app.toasts().front().id);
    GG_CHECK(s.itemExists((toast + "/###toast_close").c_str()));
    GG_CHECK_STR_EQ(s.app.errorMessage(), "Something minor happened");
    ctx->ItemClick((toast + "/###toast_close").c_str());
    ctx->Yield(2);
    GG_CHECK(s.app.toasts().empty());
    // Hovering keeps a notification up: move the mouse away from the corner first.
    ctx->MouseMoveToPos(ImGui::GetMainViewport()->GetCenter());
    s.app.notify(ggui::App::Notice::Info, "Test info", "Fades out");
    GG_CHECK(s.waitUntil([&] { return s.app.toasts().empty(); }, 15.0f));
}

GG_TEST("shell", "repository kinds: bare, unborn, linked worktree, SHA-256, detached")
{
    const fs::path bare = s.fixture(Recipe::Bare);
    GG_REQUIRE(s.openRepository(bare));
    GG_CHECK(s.session()->snapshot()->bare);
    GG_CHECK(!s.itemExists("//History/**/###row_wt"));
    GG_CHECK(s.session()->history().rows().size() == 4);

    const fs::path unborn = s.fixture(Recipe::Unborn);
    GG_REQUIRE(s.openRepository(unborn));
    GG_CHECK(s.session()->snapshot()->headUnborn);
    GG_CHECK_STR_EQ(s.itemText("//###Toolbar/###tb_branch"), "main");
    GG_CHECK(s.session()->history().rows().empty());
    GG_CHECK(s.waitUntil([&] { return s.session()->status() && s.session()->status()->untracked.size() == 1; }));

    const fs::path wts = s.fixture(Recipe::LinkedWorktrees);
    const fs::path wt1 = s.root() / (wts.filename().string() + "-wt1");
    GG_REQUIRE(s.openRepository(wt1));
    GG_CHECK_STR_EQ(s.session()->snapshot()->worktreeId, wt1.filename().string());
    GG_CHECK_STR_EQ(s.itemText("//###Toolbar/###tb_branch"), "wt1");

    const fs::path sha = s.fixture(Recipe::Sha256);
    GG_REQUIRE(s.openRepository(sha));
    GG_CHECK_STR_EQ(s.session()->snapshot()->objectFormat, "sha256");
    GG_CHECK_EQ(s.session()->snapshot()->head.hex(), s.head(sha));
    GG_CHECK(s.session()->history().rows().size() == 4);

    const fs::path linear = s.fixture(Recipe::Linear);
    s.git(linear, {"switch", "-q", "--detach", "HEAD~1"});
    GG_REQUIRE(s.openRepository(linear));
    GG_CHECK_STR_EQ(s.itemText("//###Toolbar/###tb_branch"), "detached");
}

GG_TEST("shell", "repository state badge")
{
    const std::pair<Recipe, const char*> cases[] = {{Recipe::MidMerge, "MERGING"}, {Recipe::MidRebase, "REBASING"},
        {Recipe::MidRebaseApply, "REBASING"}, {Recipe::MidCherryPick, "CHERRY-PICKING"},
        {Recipe::MidRevert, "REVERTING"}, {Recipe::Bisecting, "BISECTING"}};
    for (const auto& [recipe, badge] : cases) {
        const fs::path repo = s.fixture(recipe);
        GG_REQUIRE(s.openRepository(repo));
        const std::string text = s.itemText("//###Toolbar/###tb_state");
        if (text.rfind(badge, 0) != 0)
            ctx->LogError("%s: badge '%s', expected '%s'", recipeName(recipe), text.c_str(), badge);
        GG_CHECK(text.rfind(badge, 0) == 0);
    }
    const auto snap = s.session()->snapshot();
    GG_CHECK(snap->state == ggui::core::RepoState::Bisecting);
    const fs::path rebase = s.fixture(Recipe::MidRebase, "rebase-detail");
    GG_REQUIRE(s.openRepository(rebase));
    GG_CHECK(s.session()->snapshot()->state == ggui::core::RepoState::RebasingInteractive);
    GG_CHECK_STR_EQ(s.session()->snapshot()->stateDetail, "1/1");
    GG_CHECK_STR_EQ(s.itemText("//###Toolbar/###tb_state"), "REBASING 1/1");
    const fs::path apply = s.fixture(Recipe::MidRebaseApply, "apply-detail");
    GG_REQUIRE(s.openRepository(apply));
    GG_CHECK(s.session()->snapshot()->state == ggui::core::RepoState::Rebasing);
    GG_CHECK(s.itemText("//###Toolbar/###tb_state").rfind("REBASING", 0) == 0);
    const fs::path clean = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(clean));
    GG_CHECK(!s.itemExists("//###Toolbar/###tb_state"));
}

GG_TEST("shell", "git am stopped on a conflict shows APPLYING MAILBOX")
{
    const fs::path repo = s.fixture(Recipe::MidRebaseApply, "am-state");
    s.git(repo, {"rebase", "--abort"});
    const std::string patch = s.gitOut(repo, {"format-patch", "-1", "--stdout", "theirs"});
    s.gitMayFail(repo, {"am", "-3"}, patch + "\n");
    GG_REQUIRE(fs::exists(repo / ".git" / "rebase-apply" / "applying"));
    GG_REQUIRE(s.openRepository(repo));
    GG_CHECK(s.session()->snapshot()->state == ggui::core::RepoState::Applying);
    GG_CHECK(s.itemText("//###Toolbar/###tb_state").rfind("APPLYING MAILBOX", 0) == 0);
}

GG_TEST("shell", "Repository menu: copy path, refresh, working directory, settings, quit")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const fs::path opened = s.fakeTool(kFileManager);
    GG_REQUIRE(s.openRepository(repo));
    ctx->MenuClick("//##MainMenuBar/Repository/Copy path");
    GG_CHECK_STR_EQ(s.clipboard(), repo.string());

    auto generation = [&] { return s.session()->snapshot()->generation; };
    std::uint64_t g = generation();
    ctx->MenuClick("//##MainMenuBar/Repository/Refresh");
    GG_CHECK(s.waitUntil([&] { return generation() > g; }));
    g = generation();
    ctx->KeyPress(ImGuiKey_F5);
    GG_CHECK(s.waitUntil([&] { return generation() > g; }));
    g = generation();
    ctx->ItemClick("//###Toolbar/###tb_refresh");
    GG_CHECK(s.waitUntil([&] { return generation() > g; }));

    ctx->MenuClick("//##MainMenuBar/Repository/Open working directory");
    GG_CHECK(s.waitUntil([&] {
        return s.read(opened.parent_path(), opened.filename().string()).find(repo.string()) != std::string::npos;
    }));
    // The toolbar folder button opens it too.
    s.write(opened.parent_path(), opened.filename().string(), "");
    ctx->ItemClick("//###Toolbar/###tb_open");
    GG_CHECK(s.waitUntil([&] {
        return s.read(opened.parent_path(), opened.filename().string()).find(repo.string()) != std::string::npos;
    }));

    ctx->MenuClick("//##MainMenuBar/Repository/Settings...");
    ctx->Yield(2);
    GG_CHECK(s.app.settingsOpen());
    GG_CHECK(ctx->GetWindowByRef("//Settings") != nullptr);

    const int quits = s.app.quitRequests();
    ctx->MenuClick("//##MainMenuBar/Repository/Quit");
    GG_CHECK_EQ(s.app.quitRequests(), quits + 1);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Q);
    GG_CHECK_EQ(s.app.quitRequests(), quits + 2);
    GG_CHECK(s.waitIdle());
}

GG_TEST("shell", "View menu: panels, next/previous changed file, reset layout")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    auto& panels = s.app.settings().data().panels;
    ctx->MenuClick("//##MainMenuBar/View/History");
    ctx->Yield(2);
    GG_CHECK(!panels["History"]);
    GG_CHECK(!ctx->GetWindowByRef("//History")->Active);
    ctx->MenuClick("//##MainMenuBar/View/History");
    ctx->Yield(2);
    GG_CHECK(panels["History"]);

    // Next / previous changed file (menu and keys).
    auto current = [&]() -> std::string {
        const auto* r = s.session()->changes().current();
        return r ? r->path : std::string();
    };
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->changes().rows().empty(); }));
    const auto& rows = s.session()->changes().rows();
    const std::string first = rows[0].path;
    const std::string second = rows[1].path;
    ctx->MenuClick("//##MainMenuBar/View/Next changed file");
    GG_CHECK_STR_EQ(current(), first);
    ctx->KeyPress(ImGuiKey_F6);
    GG_CHECK_STR_EQ(current(), second);
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_F6);
    GG_CHECK_STR_EQ(current(), first);
    ctx->KeyPress(ImGuiKey_F6);
    ctx->MenuClick("//##MainMenuBar/View/Previous changed file");
    GG_CHECK_STR_EQ(current(), first);

    // Hide Diff, show and undock Blame, then reset the layout: Diff back, Blame hidden again.
    ctx->MenuClick("//##MainMenuBar/View/Diff");
    ctx->Yield(2);
    s.showPanel("Blame");
    ctx->DockClear("Blame", nullptr);
    ctx->Yield(2);
    GG_CHECK(dockOf(ctx, "//Blame") == nullptr);
    ctx->MenuClick("//##MainMenuBar/View/Reset layout");
    ctx->Yield(4);
    GG_CHECK(panels["Diff"]);
    GG_CHECK(!panels["Blame"]);
    s.showPanel("Blame");
    ctx->Yield(2);
    GG_CHECK(dockOf(ctx, "//Diff") != nullptr && dockOf(ctx, "//Blame") == dockOf(ctx, "//Diff"));
}

GG_TEST("shell", "ini load skips split dock nodes")
{
    // A hidden window can save a DockId that names a split node. The ini load must not bind it.
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    ctx->MenuClick("//##MainMenuBar/View/Diff");
    ctx->Yield(2);
    s.showPanel("Blame");
    ctx->DockClear("Blame", nullptr);
    ctx->Yield(2);
    ImGuiWindow* diff = ImGui::FindWindowByName("Diff");
    GG_REQUIRE(diff != nullptr);
    GG_REQUIRE(diff->DockNode == nullptr && diff->DockId != 0);
    ImGuiDockNode* saved = ImGui::DockBuilderGetNode(diff->DockId);
    GG_REQUIRE(saved != nullptr && saved->IsSplitNode());
    ImGui::GetIO().WantSaveIniSettings = true;
    ctx->Yield(2);
    GG_REQUIRE(s.waitIdle());
    s.showPanel("Diff");
    ctx->Yield(2);
    s.app.resetForTest();
    ImGuiContext& g = *ctx->UiContext;
    bool sawSplit = false;
    for (int i = 0; i < g.DockContext.Nodes.Data.Size; i++) {
        auto* node = static_cast<ImGuiDockNode*>(g.DockContext.Nodes.Data[i].val_p);
        if (node && node->IsSplitNode()) {
            sawSplit = true;
            GG_CHECK(node->Windows.Size == 0 && node->TabBar == nullptr);
        }
    }
    GG_CHECK(sawSplit);
    s.app.resetForTest();
}

GG_TEST("shell", "a reset drops work that an earlier phase posted")
{
    bool ran = false;
    s.app.post([&ran] { ran = true; });
    s.app.resetForTest();
    ctx->Yield(3);
    GG_CHECK(!ran);
}

GG_TEST("shell", "settings persist across restarts")
{
    s.app.openSettings();
    ctx->Yield(2);
    ctx->ItemInputValue("//Settings/##settings_tabs/General/UI scale##scale", 150);
    ctx->Yield(2);
    s.comboSelect("//Settings/##settings_tabs/General/Theme##theme", "Light");
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.app.settings().data().uiScale > 1.49f && s.app.settings().data().uiScale < 1.51f);
    // A fresh ggui process (a restart) reads them back.
    const fs::path log = s.path("restart.log");
    auto r = s.runGgui({"--smoke"}, {{"GGUI_LOG_FILE", log.string()}});
    GG_CHECK(r.ok());
    const std::string text = s.read(log.parent_path(), log.filename().string());
    GG_CHECK(text.find("scale=1.50 theme=light") != std::string::npos);
}

GG_TEST("shell", "UI scale is 100 percent by default")
{
    GG_CHECK_EQ(s.app.settings().data().uiScale, 1.0f);
    GG_CHECK_EQ(ggui::theme().scale(), 1.0f);
    GG_CHECK_EQ(ImGui::GetStyle().FontScaleMain, 1.0f);
}

GG_TEST("shell", "Ctrl+wheel anywhere changes the UI scale")
{
    ggui::SettingsData& d = s.app.settings().data();
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    ctx->Yield(2);
    // The middle of the main viewport: no window of the test takes the wheel there.
    ctx->MouseMoveToPos(ImGui::GetMainViewport()->GetCenter());
    // The wheel alone scrolls, it does not zoom.
    ctx->MouseWheelY(1.0f);
    ctx->Yield(2);
    GG_CHECK_EQ(d.uiScale, 1.0f);
    // One notch is 10 %; up zooms in, down zooms out.
    ctx->KeyDown(ImGuiMod_Ctrl);
    ctx->MouseWheelY(1.0f);
    ctx->Yield(2);
    GG_CHECK(d.uiScale > 1.099f && d.uiScale < 1.101f);
    GG_CHECK_EQ(ggui::theme().scale(), d.uiScale);
    GG_CHECK_EQ(ImGui::GetStyle().FontScaleMain, d.uiScale);
    ctx->MouseWheelY(-3.0f);
    ctx->Yield(2);
    GG_CHECK(d.uiScale > 0.799f && d.uiScale < 0.801f);
    // The limits are those of the Settings slider.
    ctx->MouseWheelY(-20.0f);
    ctx->Yield(2);
    GG_CHECK(d.uiScale > 0.499f && d.uiScale < 0.501f);
    ctx->MouseWheelY(40.0f);
    ctx->Yield(2);
    GG_CHECK(d.uiScale > 2.999f && d.uiScale < 3.001f);
    ctx->KeyUp(ImGuiMod_Ctrl);
    // The change is saved: a fresh process reads it back.
    GG_REQUIRE(s.waitIdle());
    const fs::path log = s.path("zoom.log");
    auto r = s.runGgui({"--smoke"}, {{"GGUI_LOG_FILE", log.string()}});
    GG_CHECK(r.ok());
    GG_CHECK(s.read(log.parent_path(), log.filename().string()).find("scale=3.00") != std::string::npos);
}

GG_TEST("shell", "Ctrl+wheel over a window that takes the wheel does not change the UI scale")
{
    ggui::SettingsData& d = s.app.settings().data();
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    // A window of its own, drawn each frame while the test runs: its button takes the wheel.
    ctx->Test->GuiFunc = [](ImGuiTestContext*) {
        ImGui::SetNextWindowPos(ImVec2(200.0f, 200.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(240.0f, 120.0f), ImGuiCond_Always);
        ImGui::Begin("ZoomCatcher", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking);
        ImGui::Button("Catcher##zoom_catcher", ImVec2(200.0f, 60.0f));
        ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
        ImGui::End();
    };
    ctx->Yield(3);
    ctx->MouseMove("//ZoomCatcher/Catcher##zoom_catcher");
    ctx->KeyDown(ImGuiMod_Ctrl);
    ctx->MouseWheelY(2.0f);
    ctx->Yield(2);
    GG_CHECK_EQ(d.uiScale, 1.0f);
    // The same wheel turn away from the window zooms.
    ctx->MouseMoveToPos(ImVec2(ImGui::GetMainViewport()->GetCenter().x + 300.0f, ImGui::GetMainViewport()->GetCenter().y));
    ctx->MouseWheelY(2.0f);
    ctx->Yield(2);
    GG_CHECK(d.uiScale > 1.199f && d.uiScale < 1.201f);
    ctx->KeyUp(ImGuiMod_Ctrl);
    ctx->Test->GuiFunc = nullptr;
    ctx->Yield(2);
}

GG_TEST("shell", "textElided draws no ellipsis for text that fits, at any fractional position")
{
    // A message that fits is clipped to its own width. The width must survive the float sum with the position.
    const std::string text = "XXXXXXX-XXXXX: Render layers plugin.\n";
    std::vector<int> glyphVertices;
    std::vector<ImVec2> lastGlyphUv;
    ctx->Test->GuiFunc = [&](ImGuiTestContext*) {
        ImGui::SetNextWindowPos(ImVec2(50.0f, 50.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(600.0f, 120.0f), ImGuiCond_Always);
        ImGui::Begin("ElideProbe", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking);
        glyphVertices.clear();
        lastGlyphUv.clear();
        for (int i = 0; i < 400; ++i) {
            ImGui::SetCursorScreenPos(ImVec2(60.0f + static_cast<float>(i) * 0.0371f, 60.0f));
            const int before = ImGui::GetWindowDrawList()->VtxBuffer.Size;
            // The width is exactly the width of the text, as in a table cell that is as wide as the text.
            const float width = ImGui::CalcTextSize("XXXXXXX-XXXXX: Render layers plugin.").x;
            ggui::textElided(text, nullptr, false, width);
            glyphVertices.push_back(ImGui::GetWindowDrawList()->VtxBuffer.Size - before);
            // The last glyph is the final "." of the text, or the ellipsis when the text is cut.
            lastGlyphUv.push_back(ImGui::GetWindowDrawList()->VtxBuffer.back().uv);
        }
        ImGui::End();
    };
    ctx->Yield(3);
    ctx->Test->GuiFunc = nullptr;
    ctx->Yield(2);
    GG_REQUIRE(!glyphVertices.empty());
    GG_CHECK(glyphVertices.front() > 0);
    for (const int v : glyphVertices)
        GG_CHECK_EQ(v, glyphVertices.front());
    for (const ImVec2& uv : lastGlyphUv)
        GG_CHECK(uv.x == lastGlyphUv.front().x && uv.y == lastGlyphUv.front().y);
}

GG_TEST("shell", "view settings persist across a restart")
{
    // Stashes (History) and the Diff controls are stored in imgui.ini ([GGUIView]), not settings.json.
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemUncheck("//History/Stashes##hist_stashes");
    s.comboSelect("//Diff/##diff_view", "Side by side");
    s.comboSelect("//Diff/##diff_ws", "Whitespace: ignore all");
    ctx->ItemInputValue("//Diff/Context##diff_context", 5);
    ctx->ItemCheck("//History/Conflicted only##hist_conflicted");
    // The interactive rebase editor is not opened here: its "Newest first" is set as the checkbox does.
    s.app.settings().data().rebaseNewestFirst = true;
    s.app.settings().data().branchesHideNew = true;
    s.app.settings().data().tagsHideNew = true;
    ggui::Settings::markViewDirty();
    ctx->Yield(2);
    size_t n = 0;
    const char* raw = ImGui::SaveIniSettingsToMemory(&n);
    const std::string ini(raw, n);
    for (const char* want : {"[GGUIView][History]", "Stashes=0", "ConflictedOnly=1", "[GGUIView][Diff]", "SideBySide=1", "Whitespace=2", "Context=5", "[GGUIView][Rebase]", "NewestFirst=1", "[GGUIView][Branches]", "HideNew=1", "[GGUIView][Tags]"})
    {
        const bool found = ini.find(want) != std::string::npos;
        if (!found)
            ctx->LogError("imgui.ini lacks %s:\n%s", want, ini.c_str());
        GG_CHECK(found);
    }
    // The imgui.ini write is requested by MarkIniSettingsDirty (WantSaveIniSettings): force it here.
    ImGui::GetIO().WantSaveIniSettings = true;
    ctx->Yield(2);
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.read(s.root() / "prefs", "imgui.ini").find("Whitespace=2") != std::string::npos);

    s.app.resetForTest();
    ctx->Yield(2);
    const auto& d = s.app.settings().data();
    GG_CHECK(!d.historyShowStashes);
    GG_CHECK(d.diffSideBySide);
    GG_CHECK_EQ(d.diffWhitespace, 2);
    GG_CHECK_EQ(d.diffContext, 5);
    GG_CHECK(d.historyConflictedOnly);
    GG_CHECK(d.rebaseNewestFirst);
    GG_CHECK(d.branchesHideNew);
    GG_CHECK(d.tagsHideNew);
    GG_REQUIRE(s.openRepository(repo));
    ctx->Yield(2);
    const ImGuiTestItemInfo stashes = ctx->ItemInfo("//History/Stashes##hist_stashes");
    GG_CHECK((stashes.StatusFlags & ImGuiItemStatusFlags_Checked) == 0);
    const ImGuiTestItemInfo conflicted = ctx->ItemInfo("//History/Conflicted only##hist_conflicted");
    GG_CHECK((conflicted.StatusFlags & ImGuiItemStatusFlags_Checked) != 0);
    ctx->ItemUncheck("//History/Conflicted only##hist_conflicted");
    GG_CHECK(!s.app.settings().data().historyConflictedOnly);
}

GG_TEST("shell", "the ini wins over settings.json, which is only a fallback")
{
    const fs::path prefs = s.root() / "prefs";
    auto restart = [&] {
        s.app.resetForTest();
        ctx->Yield(2);
    };
    // The app saves the ini on its I/O thread: a save still on its way would replace the file written here.
    auto writeIni = [&](const std::string& text) {
        GG_REQUIRE(s.waitIdle());
        s.write(prefs, "imgui.ini", text);
    };
    // No imgui.ini: the values an earlier version kept in settings.json apply. (A save the app posted
    // before the test began would make one.)
    GG_REQUIRE(s.waitIdle());
    std::error_code ec;
    fs::remove(prefs / "imgui.ini", ec);
    s.write(prefs, "settings.json", R"({"diff":{"sideBySide":true,"context":7},"historyShowStashes":false})");
    restart();
    GG_CHECK(s.app.settings().data().diffSideBySide);
    GG_CHECK_EQ(s.app.settings().data().diffContext, 7);
    GG_CHECK(!s.app.settings().data().historyShowStashes);
    // With one, its values win; the rest still come from settings.json.
    writeIni(
        "[GGUIView][Diff]\nContext=9\n\n[GGUIView][History]\nConflictedOnly=1\n\n[GGUIView][Rebase]\nNewestFirst=1\n\n");
    restart();
    GG_CHECK_EQ(s.app.settings().data().diffContext, 9);
    GG_CHECK(s.app.settings().data().historyConflictedOnly);
    GG_CHECK(s.app.settings().data().rebaseNewestFirst);
    GG_CHECK(s.app.settings().data().diffSideBySide);
    GG_CHECK(!s.app.settings().data().historyShowStashes);
    // Out-of-range values are clamped; unknown keys, sections and garbage are ignored.
    writeIni(
        "[GGUIView][Diff]\nContext=999\nWhitespace=-4\nBogus=1\nNoValue\nSideBySide=x\n\n"
        "[GGUIView][Nowhere]\nContext=1\n\n");
    restart();
    GG_CHECK_EQ(s.app.settings().data().diffContext, 100);
    GG_CHECK_EQ(s.app.settings().data().diffWhitespace, 0);
    GG_CHECK(s.app.settings().data().diffSideBySide);
    // The next settings.json save no longer holds them.
    s.app.openSettings();
    ctx->Yield(2);
    s.comboSelect("//Settings/##settings_tabs/General/Theme##theme", "Light");
    GG_REQUIRE(s.waitIdle());
    const std::string saved = s.read(prefs, "settings.json");
    GG_CHECK(saved.find("\"light\"") != std::string::npos);
    GG_CHECK(saved.find("sideBySide") == std::string::npos);
    GG_CHECK(saved.find("historyShowStashes") == std::string::npos);
    GG_CHECK(saved.find("\"window\"") == std::string::npos);
}

GG_TEST("shell", "auto-open argv[1], else the most recent existing repository")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const fs::path log1 = s.path("first.log");
    auto r = s.runGgui({"--smoke", repo.string()}, {{"GGUI_LOG_FILE", log1.string()}});
    GG_CHECK(r.ok());
    GG_CHECK(s.read(s.root(), "first.log").find("opening " + repo.string()) != std::string::npos);
    // Now the settings list it as recent; a missing repository in front is skipped.
    const fs::path prefs = s.root() / "prefs";
    std::string json = s.read(prefs, "settings.json");
    const auto pos = json.find("\"recent\": [");
    GG_REQUIRE(pos != std::string::npos);
    json.insert(pos + 11, "\"" + (s.root() / "gone").generic_string() + "\", ");
    s.write(prefs, "settings.json", json);
    const fs::path log2 = s.path("second.log");
    r = s.runGgui({"--smoke"}, {{"GGUI_LOG_FILE", log2.string()}});
    if (!r.ok())
        ctx->LogError("second run: %s\n%s", r.message().c_str(), r.err.c_str());
    GG_CHECK(r.ok());
    const std::string text = s.read(s.root(), "second.log");
    GG_CHECK(text.find("opening " + repo.string()) != std::string::npos);
    GG_CHECK(text.find("opening " + (s.root() / "gone").string()) == std::string::npos);
}

GG_TEST("shell", "auto-open argv[1] keeps a non-ASCII folder name with a space (GG-115)")
{
    // A lossy ANSI argv on Windows would change the name; the child logs the path it opens.
    const std::string name = "\xC5\xBE-\xE6\x97\xA5\xE6\x9C\xAC x";
    const fs::path repo = s.fixture(Recipe::Linear, name);
    const fs::path log = s.path("utf8.log");
    auto r = s.runGgui({"--smoke", repo.string()}, {{"GGUI_LOG_FILE", log.string()}});
    GG_CHECK(r.ok());
    GG_CHECK(s.read(s.root(), "utf8.log").find("opening " + repo.string()) != std::string::npos);
}

GG_TEST("shell", "toolbar HEAD: short ID text, click to copy; copy items")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string head = s.head(repo);
    const std::string shortHead = head.substr(0, 7);
    GG_CHECK_STR_EQ(s.itemText("//###Toolbar/###tb_head"), shortHead);
    GG_CHECK(s.idShownDimmed("//###Toolbar", shortHead, 3));
    // Clicking the highlighted prefix copies the short ID, the dimmed rest copies the full ID; nothing is selected or highlighted.
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    s.clickIdText("//###Toolbar/###tb_head", 3, true);
    GG_CHECK_STR_EQ(s.clipboard(), shortHead);
    GG_CHECK(!s.itemDrawsBackground("//###Toolbar/###tb_head"));
    s.clickIdText("//###Toolbar/###tb_head", 3, false);
    GG_CHECK_STR_EQ(s.clipboard(), head);
    ctx->ItemClick("//###Toolbar/###tb_branch");
    ctx->Yield(3);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    GG_CHECK(ImGui::GetActiveID() == 0);
    ctx->MouseMove("//###Toolbar/###tb_head");
    GG_CHECK(!s.itemDrawsBackground("//###Toolbar/###tb_head") && !s.itemDrawsBackground("//###Toolbar/###tb_branch"));
    // No tooltip on the HEAD ID.
    ctx->SleepNoSkip(kTooltipWait, 0.1f);
    ImGuiWindow* headTip = ctx->GetWindowByRef("//##Tooltip_00");
    GG_CHECK(headTip == nullptr || !headTip->Active);
    // The window navigator (Ctrl+Tab) lists the toolbar by its title, not "(Untitled)".
    ImGuiWindow* toolbar = ctx->GetWindowByRef("//###Toolbar");
    GG_CHECK(toolbar && ImGui::FindRenderedTextEnd(toolbar->Name) != toolbar->Name);
    // Right-click offers one copy item that depends on where the click landed and on Shift.
    const std::string copyItem = "//$FOCUSED/###copy_id";
    s.rightClickIdText("//###Toolbar/###tb_head", 3, true);
    GG_CHECK_STR_EQ(s.itemLabel(copyItem.c_str()), "Copy " + shortHead + "###copy_id");
    GG_CHECK(s.itemLabel("//$FOCUSED/###Copy ID3").empty() && s.itemLabel("//$FOCUSED/###Copy ID7").empty()
        && s.itemLabel("//$FOCUSED/###Copy IDfull").empty());
    ctx->MenuClick(copyItem.c_str());
    GG_CHECK_STR_EQ(s.clipboard(), shortHead);
    s.rightClickIdText("//###Toolbar/###tb_head", 3, false);
    GG_CHECK_STR_EQ(s.itemLabel(copyItem.c_str()), "Copy " + shortHead + "###copy_id");
    ctx->MenuClick(copyItem.c_str());
    GG_CHECK_STR_EQ(s.clipboard(), shortHead);
    // Shift held at the click: the full ID, whichever part was clicked.
    s.rightClickIdText("//###Toolbar/###tb_head", 3, true, true);
    GG_CHECK_STR_EQ(s.itemLabel(copyItem.c_str()), "Copy full ID###copy_id");
    ctx->MenuClick(copyItem.c_str());
    GG_CHECK_STR_EQ(s.clipboard(), head);
    // Opened with Alt+Space (no click: the rest), the item is the 7 characters; Shift pressed while the menu is open
    // makes it the full ID, and activating it with Shift held copies that.
    s.rightClickIdText("//###Toolbar/###tb_head", 3, true);
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->Yield(2);
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->NavMoveTo("//###Toolbar/###tb_head");
    ctx->Yield(2);
    ctx->KeyPress(ImGuiMod_Alt | ImGuiKey_Space);
    ctx->Yield(3);
    GG_CHECK_STR_EQ(s.itemLabel(copyItem.c_str()), "Copy " + shortHead + "###copy_id");
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.itemLabel(copyItem.c_str()), "Copy full ID###copy_id");
    ctx->NavMoveTo(copyItem.c_str());
    ctx->Yield(2);
    ctx->KeyPress(ImGuiKey_Enter);
    ctx->KeyUp(ImGuiMod_Shift);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.clipboard(), head);
    ctx->SetInputMode(ImGuiInputSource_Mouse);
}

GG_TEST("shell", "activity spinner, task tooltip and Cancel")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->changes().rows().empty(); }));
    gg::setSlowGitLatency(std::chrono::milliseconds(10000));
    ctx->KeyPress(ImGuiKey_F6); // selects a file: the diff request is now slow
    GG_CHECK(s.waitUntil([&] { return s.itemExists("//###Toolbar/##tb_activity"); }, 5.0f));
    ctx->MouseMove("//###Toolbar/##tb_activity");
    ctx->SleepNoSkip(kTooltipWait, 0.1f); // the slow git request runs for 10 s
    ImGuiWindow* tip = ctx->GetWindowByRef("//##Tooltip_00");
    GG_CHECK(tip != nullptr && tip->Active);
    GG_CHECK(!s.session()->activities().empty());
    ctx->ItemClick("//###Toolbar/Cancel##tb_cancel");
    GG_CHECK(s.waitUntil([&] { return s.session()->activities().empty(); }, 5.0f));
    gg::setSlowGitLatency(std::chrono::milliseconds(0));
    GG_CHECK(s.waitUntil([&] { return !s.itemExists("//###Toolbar/##tb_activity"); }, 5.0f));
}

GG_TEST("shell", "unusual repository states: sequences between commits, detached rebase, odd remotes, tags, stash and worktrees")
{
    // a.txt: c1 "1", c2 "2", c3 "3"; "side" changes it to "s" (s1) and adds s.txt (s2).
    const fs::path repo = s.fixture(Recipe::Empty);
    s.commitFile(repo, "a.txt", "1\n", "c1");
    const std::string c1 = s.head(repo);
    s.commitFile(repo, "a.txt", "2\n", "c2");
    const std::string c2 = s.head(repo);
    s.commitFile(repo, "a.txt", "3\n", "c3");
    s.git(repo, {"switch", "-q", "-c", "side", c1});
    s.commitFile(repo, "a.txt", "s\n", "s1");
    const std::string s1 = s.head(repo);
    s.commitFile(repo, "s.txt", "s\n", "s2");
    const std::string s2 = s.head(repo);
    s.git(repo, {"switch", "-q", "main"});
    auto snap = [&] { return s.session()->snapshot(); };

    // A cherry-pick of two commits, the conflicted first one committed by hand: git is between
    // commits (no CHERRY_PICK_HEAD, the sequence remains).
    GG_CHECK(!s.gitMayFail(repo, {"cherry-pick", s1, s2}).ok());
    s.write(repo, "a.txt", "3s\n");
    s.git(repo, {"add", "a.txt"});
    s.git(repo, {"commit", "-q", "--no-edit"});
    GG_REQUIRE(!fs::exists(repo / ".git" / "CHERRY_PICK_HEAD"));
    GG_REQUIRE(s.openRepository(repo));
    GG_CHECK(s.waitUntil([&] { return snap()->state == ggui::core::RepoState::CherryPicking; }));
    s.git(repo, {"cherry-pick", "--continue"});
    GG_CHECK(s.waitUntil([&] { return snap()->state == ggui::core::RepoState::None; }));

    // The same for a revert of two commits.
    GG_CHECK(!s.gitMayFail(repo, {"revert", "--no-edit", c2, s2}).ok());
    s.write(repo, "a.txt", "reverted\n");
    s.git(repo, {"add", "a.txt"});
    s.git(repo, {"commit", "-q", "--no-edit"});
    GG_CHECK(s.waitUntil([&] { return snap()->state == ggui::core::RepoState::Reverting; }));
    s.git(repo, {"revert", "--quit"});

    // git rebase (not -i) of a detached HEAD stopped by a conflict.
    s.git(repo, {"switch", "-q", "--detach", c1});
    s.commitFile(repo, "a.txt", "detached\n", "d1");
    GG_CHECK(!s.gitMayFail(repo, {"rebase", "main"}).ok());
    GG_CHECK(s.waitUntil([&] { return snap()->state == ggui::core::RepoState::RebasingInteractive; }));
    GG_CHECK_STR_EQ(snap()->stateOnto, "detached HEAD");
    GG_CHECK(s.itemText("//###Toolbar/###tb_state").rfind("REBASING", 0) == 0);
    s.git(repo, {"rebase", "--abort"});
    s.git(repo, {"switch", "-q", "main"});

    // Remotes: one with only a push URL, one with no URL at all (not listed).
    s.git(repo, {"config", "remote.pushonly.pushurl", (s.root() / "nowhere.git").string()});
    s.git(repo, {"config", "remote.nourl.fetch", "+refs/heads/*:refs/remotes/nourl/*"});
    // Tags: an annotated tag of a tree, one without a message.
    s.git(repo, {"tag", "-a", "-m", "a tree", "treetag", "HEAD^{tree}"});
    const std::string tagId = s.git(repo, {"mktag"},
        "object " + c1 + "\ntype commit\ntag nomsg\ntagger T <t@example.com> 0 +0000\n").out;
    s.git(repo, {"update-ref", "refs/tags/nomsg", gg::trim(tagId)});
    // A refs/stash written by hand: a plain commit, not git stash's merge.
    s.git(repo, {"update-ref", "--create-reflog", "-m", "hand-made stash", "refs/stash", c2});
    // A linked worktree on an orphan branch (its HEAD names a branch with no commits yet).
    const fs::path orphan = s.root() / "orphan-wt";
    s.git(repo, {"worktree", "add", "-q", "--detach", orphan.string()});
    s.git(orphan, {"checkout", "-q", "--orphan", "fresh"});
    // A file replaced by a symlink (a type change). Windows makes symlinks only with Developer
    // Mode (or as administrator), and git there keeps them as files unless core.symlinks is set.
    std::error_code symlinkError;
    fs::remove(repo / "a.txt");
    fs::create_symlink("s.txt", repo / "a.txt", symlinkError);
#ifdef _WIN32
    const bool typeChange = false;
#else
    const bool typeChange = !symlinkError;
#endif
    if (!typeChange)
        s.git(repo, {"checkout", "a.txt"});
    ctx->KeyPress(ImGuiKey_F5);
    GG_REQUIRE(s.waitUntil([&] { return snap()->tags.size() == 2 && snap()->worktrees.size() == 2; }));
    std::vector<std::string> remotes;
    for (const auto& r : snap()->remotes)
        remotes.push_back(r.name + " [" + r.url + "] [" + r.pushUrl + "]");
    GG_CHECK(remotes == (std::vector<std::string>{"pushonly [] [" + (s.root() / "nowhere.git").string() + "]"}));
    for (const auto& t : snap()->tags) {
        GG_CHECK(t.annotated);
        if (t.name == "treetag")
            GG_CHECK_STR_EQ(t.target.hex(), s.revParse(repo, "HEAD^{tree}"));
        else
            GG_CHECK(t.message.empty());
    }
    GG_REQUIRE(snap()->stashes.size() == 1u);
    GG_CHECK_STR_EQ(snap()->stashes[0].base.hex(), c1);
    GG_CHECK(!snap()->stashes[0].hasIndexChanges);
    GG_CHECK_STR_EQ(snap()->worktrees[1].branch, "fresh");
    GG_CHECK(snap()->worktrees[1].head.isNull());
    s.showPanel("Remotes");
    GG_CHECK(s.textShown("//Remotes", "pushonly"));
    s.showPanel("Worktrees");
    GG_CHECK(s.textShown("//Worktrees", "fresh"));
    if (typeChange)
        GG_CHECK(s.waitUntil([&] {
            const auto st = s.session()->status();
            return st && !st->unstaged.empty() && st->unstaged[0].kind == ggui::core::ChangeKind::TypeChanged;
        }));
    fs::remove(repo / "a.txt");
    s.git(repo, {"checkout", "a.txt"});
    s.git(repo, {"update-ref", "-d", "refs/stash"});
    s.git(repo, {"worktree", "remove", "--force", orphan.string()});
}

GG_TEST("shell", "while a mutation runs every menu disables what would conflict; browsing still works")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"branch", "other", "HEAD~1"});
    s.git(repo, {"tag", "-a", "-m", "v1", "v1"});
    s.write(repo, "stashed.txt", "stash me\n");
    s.git(repo, {"add", "stashed.txt"});
    s.git(repo, {"stash", "push", "-q", "-m", "a stash"});
    // The commit waits in pre-commit until the test lets it go.
    const fs::path go = s.root() / "go";
    s.write(repo / ".git" / "hooks", "pre-commit", "#!/bin/sh\nwhile [ ! -f '" + go.string() + "' ]; do sleep 0.05; done\n");
    fs::permissions(repo / ".git" / "hooks" / "pre-commit", fs::perms::owner_all);
    GG_REQUIRE(s.openRepository(repo));
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N); // an operation for the Operations panel
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->operations().empty(); }));
    s.settle();
    // The changes come after the commit: a new commit takes the working tree changes.
    s.write(repo, "staged.txt", "staged\n");
    s.git(repo, {"add", "staged.txt"});
    s.write(repo, "untracked.txt", "untracked\n");
    const std::string tracked = gg::splitLines(s.gitOut(repo, {"ls-files"})).front();
    s.write(repo, tracked, s.read(repo, tracked) + "unstaged\n");
    GG_REQUIRE(s.waitUntil([&] {
        return s.itemExists((s.child("//Changes", "##files") + "/Untracked/untracked.txt/###file_untracked.txt").c_str());
    }));
    s.settle();
    const std::string head = s.head(repo);
    const std::string refsBefore = s.gitOut(repo, {"for-each-ref"});

    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Waits for the hook");
    s.dialogButton("Commit", "Commit");
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->actions().busy().empty(); }, 10.0f));

    // Opens the context menu of `ref`, checks that `item` is disabled, closes it.
    // With `click` it also clicks the disabled item: no second job starts and no dialog opens.
    // (No settle: the commit job runs until the test lets the hook go.)
    auto menu = [&](const std::string& ref, const char* item, bool click = false) {
        ctx->ItemClick(ref.c_str(), ImGuiMouseButton_Right);
        ctx->Yield(2);
        if (item) {
            const std::string itemRef = std::string("//$FOCUSED/") + item;
            const ImGuiTestItemInfo info = ctx->ItemInfo(itemRef.c_str());
            if (!(info.ItemFlags & ImGuiItemFlags_Disabled))
                ctx->LogError("'%s' in the menu of %s is enabled while busy", item, ref.c_str());
            GG_CHECK((info.ItemFlags & ImGuiItemFlags_Disabled) != 0);
            if (click && (info.ItemFlags & ImGuiItemFlags_Disabled)) {
                const std::string busyBefore = s.session()->actions().busy();
                ctx->ItemClick(itemRef.c_str());
                ctx->Yield(5);
                // A late second job would show as a new busy name.
                GG_CHECK(!s.waitUntil([&] { return s.session()->actions().busy() != busyBefore; }, 0.5f));
                GG_CHECK_STR_EQ(s.session()->actions().busy(), busyBefore);
                GG_CHECK(s.app.dialogs().current() == nullptr);
            }
        }
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(2);
    };
    const std::string files = s.child("//Changes", "##files");
    auto fileRef = [&](const char* group, const std::string& path) { return files + "/" + group + "/" + path + "/###file_" + path; };
    menu("//History/**/###row_wt", "Stage all", true);
    menu(fileRef("Staged", "staged.txt"), "Unstage");
    menu(fileRef("Unstaged", tracked), "Stage", true);
    menu(fileRef("Untracked", "untracked.txt"), "Intent to add");
    // Space (stage/unstage) waits too.
    ctx->ItemClick(fileRef("Unstaged", tracked).c_str());
    ctx->KeyPress(ImGuiKey_Space);
    ctx->ItemClick(fileRef("Unstaged", tracked).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((s.child("//Diff", "##diff_body") + "/###line_0").c_str()); }));
    menu(s.child("//Diff", "##diff_body") + "/###line_0", "Stage line(s)", true);
    ctx->ItemClick(fileRef("Staged", "staged.txt").c_str());
    GG_REQUIRE(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && !d->files.empty() && d->files[0].path() == "staged.txt" && s.itemExists((s.child("//Diff", "##diff_body") + "/###line_0").c_str());
    }));
    // A new file has no hunk row: its added line is row 0.
    menu(s.child("//Diff", "##diff_body") + "/###line_0", "Unstage line(s)");
    // A commit: its row, its files, its lines, its author; the Commit menu.
    const std::string older = s.revParse(repo, "HEAD~1");
    ctx->ItemClick(("//History/**/###row_" + older).c_str());
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), older); // browsing works
    menu("//History/**/###row_" + older, "Duplicate");
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->changes().rows().empty(); }));
    const std::string first = s.session()->changes().rows().front().path;
    menu(files + "/" + first + "/###file_" + first, "Move to parent");
    ctx->ItemClick((files + "/" + first + "/###file_" + first).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((s.child("//Diff", "##diff_body") + "/###line_0").c_str()); }));
    menu(s.child("//Diff", "##diff_body") + "/###line_0", "Discard line(s)");
    menu("//Change information/**/###author", "Edit author...", true);
    ctx->MenuAction(ImGuiTestAction_Hover, "//##MainMenuBar/Commit/Commit...");
    GG_CHECK((ctx->ItemInfo("//$FOCUSED/Commit...").ItemFlags & ImGuiItemFlags_Disabled) != 0);
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->KeyPress(ImGuiKey_Escape);
    // A popup left open would take the next menu click.
    GG_REQUIRE(s.waitUntil([&] { return ctx->UiContext->OpenPopupStack.Size == 0; }));
    GG_REQUIRE(s.session());
    // Keys do nothing either.
    ctx->ItemClick(("//History/**/###row_" + older).c_str());
    ctx->KeyPress(ImGuiKey_D);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    // The side panels.
    s.showPanel("Branches");
    menu("//Branches/branch_main/###branch_main", "Push", true);
    menu("//Branches/branch_other/###branch_other", "Check out");
    s.showPanel("Tags");
    menu("//Tags/tag_v1/###tag_v1", nullptr);
    s.showPanel("Stashes");
    menu("//Stashes/stash_0/###row", "Apply (restore index)", true);
    s.showPanel("Remotes");
    menu("//Remotes/remote_origin/###row", nullptr);
    s.showPanel("Reflog");
    menu("//Reflog/##reflog_table/r0/###reflog_0", "Create branch from new...", true);
    s.showPanel("Operations");
    s.settle(); // the reconcile reload replaces the operations list
    GG_REQUIRE(s.session());
    // Copy the id first: s.child runs frames, and a reload frees the string a reference would hold.
    const std::string opRowId = s.session()->operations().back().id;
    const std::string opRow = s.child("//Operations", "##ops_table") + "/**/op_" + opRowId + "/###row";
    menu(opRow, "Restore (undo this operation)", true);

    // Let the hook go: the commit lands; nothing else happened meanwhile.
    s.write(s.root(), "go", "");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != head; }, 30.0f));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"log", "-1", "--format=%s"}), "Waits for the hook");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--name-only"}), tracked); // Space did not stage it
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), head);
    GG_CHECK_EQ(gg::splitLines(s.gitOut(repo, {"for-each-ref"})).size(), gg::splitLines(refsBefore).size());
    GG_CHECK(s.app.dialogs().current() == nullptr);
}

// Opens a repository and starts a commit that waits in pre-commit until the file `go` exists.
struct BusyCommit {
    fs::path repo;
    std::string head;
};

template <class S, class C>
static void startBusyCommit(S& s, C* ctx, BusyCommit& c)
{
    c.repo = s.fixture(Recipe::WithRemote);
    const fs::path go = s.root() / "go";
    s.write(c.repo / ".git" / "hooks", "pre-commit", "#!/bin/sh\nwhile [ ! -f '" + go.string() + "' ]; do sleep 0.05; done\n");
    fs::permissions(c.repo / ".git" / "hooks" / "pre-commit", fs::perms::owner_all);
    GG_REQUIRE(s.openRepository(c.repo));
    c.head = s.head(c.repo);
    s.write(c.repo, "busy.txt", "busy\n");
    s.git(c.repo, {"add", "busy.txt"});
    s.settle();
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Waits for the hook");
    s.dialogButton("Commit", "Commit");
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->actions().busy().empty(); }, 10.0f));
}

GG_TEST("shell", "a close while a job runs asks first; Keep open keeps the repository and the job")
{
    BusyCommit c;
    startBusyCommit(s, ctx, c);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_W);
    GG_REQUIRE(s.waitUntil([&] { return s.dialogOpen("A job is running"); }, 5.0f));
    s.dialogButton("A job is running", "Keep open");
    s.settle();
    GG_REQUIRE(s.session() != nullptr);
    GG_CHECK(!s.session()->actions().busy().empty());
    s.write(s.root(), "go", "");
    GG_CHECK(s.waitUntil([&] { return s.head(c.repo) != c.head; }, 30.0f));
    s.settle();
    GG_CHECK(s.session() != nullptr);
    GG_CHECK_STR_EQ(s.gitOut(c.repo, {"log", "-1", "--format=%s"}), "Waits for the hook");
}

GG_TEST("shell", "a close while a job runs: Cancel the job and close closes the repository")
{
    BusyCommit c;
    startBusyCommit(s, ctx, c);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_W);
    GG_REQUIRE(s.waitUntil([&] { return s.dialogOpen("A job is running"); }, 5.0f));
    s.dialogButton("A job is running", "Cancel the job and close");
    GG_CHECK(s.waitUntil([&] { return s.session() == nullptr; }, 10.0f));
    s.settle(); // the kill is async: the old session must be gone before the hook may end
    s.write(s.root(), "go", ""); // lets a leftover hook end
    s.settle();
    GG_CHECK_STR_EQ(s.head(c.repo), c.head); // the cancelled commit did not land
}

GG_TEST("shell", "an open while a job runs asks first; Keep open keeps the repository and the job")
{
    BusyCommit c;
    startBusyCommit(s, ctx, c);
    const fs::path other = s.fixture(Recipe::Linear);
    const fs::path path = s.session()->path();
    s.app.openRepository(other);
    GG_REQUIRE(s.waitUntil([&] { return s.dialogOpen("A job is running"); }, 5.0f));
    s.dialogButton("A job is running", "Keep open");
    s.settle();
    GG_CHECK(s.session() != nullptr && s.session()->path() == path);
    GG_CHECK(!s.session()->actions().busy().empty());
    s.write(s.root(), "go", "");
    GG_CHECK(s.waitUntil([&] { return s.head(c.repo) != c.head; }, 30.0f));
    s.settle();
    GG_CHECK(s.session() != nullptr && s.session()->path() == path);
}

GG_TEST("shell", "an open while a job runs: Cancel the job and open opens the other repository")
{
    BusyCommit c;
    startBusyCommit(s, ctx, c);
    const fs::path other = s.fixture(Recipe::Linear);
    s.app.openRepository(other);
    GG_REQUIRE(s.waitUntil([&] { return s.dialogOpen("A job is running"); }, 5.0f));
    s.dialogButton("A job is running", "Cancel the job and open");
    GG_CHECK(s.waitUntil([&] { return s.session() && fs::equivalent(s.session()->path(), other); }, 10.0f));
    // The kill is async: wait until the old session is gone. The hook still waits, so only a real kill ends it.
    s.settle();
    s.write(s.root(), "go", ""); // lets a leftover hook end
    s.settle();
    GG_CHECK_STR_EQ(s.head(c.repo), c.head); // the cancelled commit did not land
    GG_CHECK(s.gitOut(c.repo, {"fsck", "--no-progress"}).find("error") == std::string::npos);
}

GG_TEST("shell", "a close with no job running closes at once")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    GG_REQUIRE(s.openRepository(repo));
    s.settle();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_W);
    GG_CHECK(s.waitUntil([&] { return s.session() == nullptr; }, 10.0f));
    GG_CHECK(s.app.dialogs().current() == nullptr);
}

GG_TEST("shell", "settings files from elsewhere: wrong types, not an object, not JSON; out-of-range values are clamped")
{
    // A fresh ggui (a restart) reads each settings.json; what it cannot use falls back to defaults.
    auto start = [&](const std::string& name, const std::string& json) {
        const fs::path dir = s.path("prefs-" + name);
        s.write(dir, "settings.json", json);
        const fs::path log = s.path(name + ".log");
        auto r = s.runGgui({"--smoke"}, {{"GGUI_PREF_PATH", dir.string()}, {"GGUI_LOG_FILE", log.string()}});
        GG_CHECK(r.ok());
        return s.read(log.parent_path(), log.filename().string());
    };
    GG_CHECK(start("array", "[1, 2]").find("scale=1.00 theme=dark recent=0") != std::string::npos);
    GG_CHECK(start("broken", "{\"uiScale\": ").find("ignoring unreadable settings.json") != std::string::npos);
    const std::string mixedJson =
        R"({"uiScale": 9, "theme": "light", "recent": [1, "/nowhere", null], "repos": {"/r": {"hooks": "not-now"},
            "/s": {"hooks": "never"}, "/t": {"hooks": "installed", "ignoreOldGgRefs": true}},
            "panels": {"History": true, "Diff": "yes"}, "diff": {"sideBySide": true, "context": 500, "whitespace": 9},
            "nothingStaged": "stage-selected", "askHooksOnOpen": true, "window": {"x": 10, "y": 20, "w": 800, "h": 600, "maximized": true}})";
    const std::string typesJson = R"({"recent": 5, "repos": [], "panels": 1, "diff": "x", "window": 2,
        "nothingStaged": "stage-all"})";
    GG_CHECK(start("mixed", mixedJson).find("scale=3.00 theme=light recent=1") != std::string::npos);
    GG_CHECK(start("types", typesJson).find("scale=1.00 theme=dark recent=0") != std::string::npos);
    // The other settings, read by the same parser: a wrong type is dropped, a number is clamped.
    using namespace ggui;
    // The startup read (--smoke above) shows scale, theme and recent; the rest is checked on the same fromJson.
    const SettingsData m = fromJson(nlohmann::json::parse(mixedJson));
    GG_CHECK_EQ(m.uiScale, 3.0f);
    GG_CHECK(m.panels.size() == 1 && m.panels.at("History"));
    GG_CHECK(m.diffSideBySide);
    GG_CHECK_EQ(m.diffContext, 100);
    GG_CHECK_EQ(m.diffWhitespace, 2);
    GG_CHECK(m.nothingStaged == NothingStaged::StageSelected);
    GG_CHECK(m.windowX == 10 && m.windowY == 20 && m.windowW == 800 && m.windowH == 600 && m.windowMaximized);
    const SettingsData ty = fromJson(nlohmann::json::parse(typesJson));
    GG_CHECK(ty.recent.empty() && ty.panels.empty());
    GG_CHECK(!ty.diffSideBySide && ty.diffContext == 3 && ty.diffWhitespace == 0);
    GG_CHECK(ty.nothingStaged == NothingStaged::StageAll);
    GG_CHECK(ty.windowX == -1 && ty.windowW == 0 && !ty.windowMaximized);
}

GG_TEST("shell", "command line: --list-tests, --headless, unknown options and a second path are reported")
{
    auto r = s.runGgui({"--list-tests"});
    GG_CHECK(r.ok());
    GG_CHECK(r.out.find("command line: --list-tests") != std::string::npos);
    const fs::path repo = s.fixture(Recipe::Linear);
    r = s.runGgui({"--headless", "--bogus", repo.string(), "second-path", "--smoke"});
    GG_CHECK(r.ok());
    GG_CHECK(r.err.find("ggui: unknown option --bogus") != std::string::npos);
    GG_CHECK(r.err.find("ggui: unknown option second-path") != std::string::npos);
    // No usable display, or no usable GPU driver: ggui says why and exits.
    r = s.runGgui({"--smoke"}, {{"SDL_VIDEO_DRIVER", "no-such-driver"}});
    GG_CHECK_EQ(r.exitCode, 1);
    GG_CHECK(r.err.find("SDL_Init failed") != std::string::npos);
    r = s.runGgui({"--smoke"}, {{"SDL_GPU_DRIVER", "no-such-driver"}});
    GG_CHECK_EQ(r.exitCode, 1);
    GG_CHECK(r.err.find("SDL_CreateGPUDevice failed") != std::string::npos);
}

GG_TEST("shell", "toolbar details: force with lease, push tags, a detached rebase's progress")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.commitFile(repo, "lease.txt", "ahead\n", "Ahead of the remote"); // a Cancel that pushed would move the remote
    GG_REQUIRE(s.openRepository(repo));
    // Force with lease against the upstream asks first; Push tags goes to the upstream's remote.
    ctx->ItemClick("//###Toolbar/###tb_push_menu");
    ctx->ItemClick("//$FOCUSED/Force with lease...");
    const std::string refsBefore = s.gitOut(repo, {"for-each-ref"}), headBefore = s.head(repo);
    const fs::path remote = fs::path(s.gitOut(repo, {"remote", "get-url", "origin"}).substr(7));
    const std::string remoteRefsBefore = s.gitOut(remote, {"for-each-ref"});
    GG_REQUIRE(s.dialogOpen("Force push"));
    GG_CHECK(s.app.dialogs().current()->message.find("(--force-with-lease)") != std::string::npos);
    s.dialogButton("Force push", "Cancel");
    s.settle();
    GG_CHECK(s.app.dialogs().current() == nullptr);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"for-each-ref"}), refsBefore);
    GG_CHECK_STR_EQ(s.head(repo), headBefore);
    GG_CHECK_STR_EQ(s.gitOut(remote, {"for-each-ref"}), remoteRefsBefore);
    s.git(repo, {"tag", "pushed-tag"});
    ctx->ItemClick("//###Toolbar/###tb_push_menu");
    ctx->ItemClick("//$FOCUSED/Push tags");
    GG_CHECK(s.waitUntil([&] { return s.gitMayFail(remote, {"rev-parse", "-q", "--verify", "refs/tags/pushed-tag"}).ok(); }));
    s.settle();
    // Without an upstream, Force with lease is a Push to.
    s.git(repo, {"switch", "-q", "-c", "local-only"});
    GG_REQUIRE(s.waitUntil([&] { return s.session()->snapshot()->headBranch == "local-only"; }));
    ctx->ItemClick("//###Toolbar/###tb_push_menu");
    ctx->ItemClick("//$FOCUSED/Force with lease...");
    GG_REQUIRE(s.dialogOpen("Push to"));
    s.dialogButton("Push to", "Cancel");
    s.settle();
    GG_CHECK(s.app.dialogs().current() == nullptr);
    GG_CHECK(!s.gitMayFail(remote, {"rev-parse", "-q", "--verify", "refs/heads/local-only"}).ok());
    // A rebase of a detached HEAD, stopped: the progress view names it.
    s.git(repo, {"switch", "-q", "--detach", "HEAD~1"});
    const fs::path list = s.root() / "todo.txt";
    std::ofstream(list) << "edit " << s.head(repo) << "\n";
    ggui::setEnv("GIT_SEQUENCE_EDITOR", "cp '" + list.generic_string() + "'");
    s.git(repo, {"rebase", "-q", "-i", "HEAD~1"});
    ggui::unsetEnv("GIT_SEQUENCE_EDITOR");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//###Toolbar/Progress##tb_rebase_progress"); }));
    ctx->ItemClick("//###Toolbar/Progress##tb_rebase_progress");
    ctx->Yield(2);
    GG_CHECK(s.textShown("//$FOCUSED", "Rebasing detached"));
    ctx->KeyPress(ImGuiKey_Escape);
    s.git(repo, {"rebase", "--abort"});
}

GG_TEST("shell", "recent repositories whose state changed: upstream gone, unborn branch with an upstream, no longer a repository")
{
    const fs::path gone = s.fixture(Recipe::WithRemote, "upstream-gone");
    const fs::path unborn = s.fixture(Recipe::Empty, "unborn-upstream");
    const fs::path notRepo = s.path("was-a-repo"); // not tracked: it stops being a repository
    s.git(s.root(), {"init", "-q", "-b", "main", notRepo.string()});
    s.commitFile(notRepo, "a.txt", "a\n", "first");
    for (const fs::path& p : {gone, unborn, notRepo})
        GG_REQUIRE(s.openRepository(p));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitIdle()); // the retired session's last jobs still write to was-a-repo/.git
    s.git(gone, {"remote", "set-head", "origin", "-d"});
    s.git(gone, {"update-ref", "-d", "refs/remotes/origin/main"});
    s.git(unborn, {"config", "branch.main.remote", "origin"});
    s.git(unborn, {"config", "branch.main.merge", "refs/heads/main"});
    fs::rename(notRepo / ".git", s.path("was-a-repo.git")); // back at the end
    // Opening Welcome again reads the summaries anew.
    GG_REQUIRE(s.openRepository(gone));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.waitUntil([&] { return s.app.recentRowText(0).find("main@origin") != std::string::npos; }));
    GG_CHECK(s.app.recentRowText(0).find(ICON_MS_ARROW_UPWARD_ALT) == std::string::npos); // no ahead/behind without the ref
    // The warning triangle comes before the name, and the reason is the detail (GG-70).
    GG_CHECK(s.app.recentRowText(1).rfind(ICON_MS_WARNING " " + notRepo.filename().string(), 0) == 0);
    GG_CHECK(s.app.recentRowText(1).find("  \xe2\x80\x94  not a repository") != std::string::npos);
    GG_CHECK(s.app.recentRowText(2).find("  \xe2\x80\x94  main") != std::string::npos);
    fs::rename(s.path("was-a-repo.git"), notRepo / ".git");
}

GG_TEST("shell", "recent repositories: a switch to another repository reads the summary of the old one anew")
{
    const fs::path a = s.fixture(Recipe::WithRemote, "switch-a");
    const fs::path b = s.fixture(Recipe::Linear, "switch-b");
    const std::string ahead1 = "main@origin " ICON_MS_ARROW_UPWARD_ALT "1 " ICON_MS_ARROW_DOWNWARD_ALT "1";
    const std::string ahead2 = "main@origin " ICON_MS_ARROW_UPWARD_ALT "2 " ICON_MS_ARROW_DOWNWARD_ALT "1";
    // Closing A stores its summary: ahead 1, behind 1.
    GG_REQUIRE(s.openRepository(a));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitUntil([&] { return s.app.recentRowText(0).find(ahead1) != std::string::npos; }));
    // A commit while A is open makes the stored summary old; B opens in its place, without a close (as a click on
    // the switcher does).
    GG_REQUIRE(s.openRepository(a));
    s.commitFile(a, "switch.txt", "x\n", "ahead by two");
    s.app.openRepository(b);
    GG_REQUIRE(s.waitUntil([&] { return s.session() && s.session()->opened() && s.session()->path() == b; }));
    // Most recent first: B (0), A (1).
    GG_CHECK(s.waitUntil([&] { return s.app.recentRowText(1).find(ahead2) != std::string::npos; }));
}

// Closes the open popups with Escape, no mouse click. The pointer leaves the screen, else it reopens a submenu
// it hovers (an Escape ends the editing of a text field first).
static bool closePopups(ImGuiTestContext* ctx, int maxPresses = 4)
{
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    for (int i = 0; i < maxPresses && ImGui::GetCurrentContext()->OpenPopupStack.Size > 0; ++i) {
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(2);
    }
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    return ImGui::GetCurrentContext()->OpenPopupStack.Size == 0;
}

GG_TEST("shell", "recent repositories: the switcher shows the detail, elides long names, filters, and the field is as wide as the longest row")
{
    const std::string longBranch = "feature/a-very-long-branch-name-for-the-switcher";
    const std::string hashBranch = "fix##123-a-very-long-branch-name-for-the-switcher"; // "##" is part of the name
    const fs::path a = s.fixture(Recipe::Linear, "elided-repository-with-a-long-name");
    const fs::path b = s.fixture(Recipe::WithRemote, "plain-b");
    const fs::path c = s.fixture(Recipe::Linear, "c");
    s.git(a, {"branch", "-m", "main", longBranch});
    s.git(c, {"branch", "-m", "main", hashBranch});
    for (const fs::path& repo : {a, b, c})
        GG_REQUIRE(s.openRepository(repo));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitIdle());
    const auto& settings = s.app.settings().data();
    // Most recent first: c (0), b (1), a (2).
    GG_REQUIRE(s.waitUntil([&] {
        return s.app.recentMenuText(0).find("  ") != std::string::npos && s.app.recentMenuText(1).find("main@origin") != std::string::npos
            && s.app.recentMenuText(2).find("  ") != std::string::npos;
    }));
    const std::string shortName = ggui::elideMiddle(longBranch, settings.historyBadgePrefix, settings.historyBadgeSuffix);
    const std::string shortHash = ggui::elideMiddle(hashBranch, settings.historyBadgePrefix, settings.historyBadgeSuffix);
    GG_REQUIRE(shortName != longBranch);
    GG_REQUIRE(shortHash != hashBranch);
    const std::string textC = s.app.recentMenuText(0), textB = s.app.recentMenuText(1), textA = s.app.recentMenuText(2);
    GG_CHECK(textA.find(shortName) != std::string::npos);
    GG_CHECK(textA.find(longBranch) == std::string::npos);
    GG_CHECK(textB.find("  main@origin") != std::string::npos);
    GG_CHECK_STR_EQ(textC, "c  " + shortHash);

    // The switcher has the rows and a filter field, as wide as the longest row of all.
    ctx->ItemClick("//###Toolbar/##tb_repo");
    ctx->Yield(2);
    for (const char* row : {"0", "1", "2"})
        GG_CHECK(s.itemExists((std::string("//##Combo_00/###switch_") + row).c_str()));
    // The whole text shows, also after a "##" in the branch name (the label is cut at 31 characters).
    GG_CHECK(s.itemLabel("//##Combo_00/###switch_0").find("123-a-v") != std::string::npos);
    const float widest = std::max({ImGui::CalcTextSize(textA.c_str()).x, ImGui::CalcTextSize(textB.c_str()).x, ImGui::CalcTextSize(textC.c_str()).x});
    GG_REQUIRE(widest > ImGui::GetFontSize() * 16.0f);
    const float field = ctx->ItemInfo("//##Combo_00/##tb_repo_filter").RectFull.GetWidth();
    GG_CHECK(std::abs(field - widest) < 1.5f);
    // The filter hides the rows that do not match; the field keeps its width.
    ctx->ItemInputValue("//##Combo_00/##tb_repo_filter", "plain-b");
    ctx->Yield(2);
    GG_CHECK(s.itemExists("//##Combo_00/###switch_1"));
    GG_CHECK(!s.itemExists("//##Combo_00/###switch_0"));
    GG_CHECK(!s.itemExists("//##Combo_00/###switch_2"));
    GG_CHECK(std::abs(ctx->ItemInfo("//##Combo_00/##tb_repo_filter").RectFull.GetWidth() - field) < 0.5f);
    // A filter belongs to one opening: the Recent menu starts with all rows and an empty field.
    GG_REQUIRE(closePopups(ctx, 2)); // the first Escape ends the editing of the field
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    for (const char* row : {"0", "1", "2"})
        GG_CHECK(s.itemExists((std::string("//###Menu_01/###recent_menu_") + row).c_str()));
    GG_CHECK(std::abs(ctx->ItemInfo("//###Menu_01/##recent_filter").RectFull.GetWidth() - field) < 1.5f);
    GG_CHECK(s.itemLabel("//###Menu_01/###recent_menu_0").find("123-a-v") != std::string::npos);
    // No popup stays open for the next test.
    GG_REQUIRE(closePopups(ctx));

    // Many entries: the rows scroll in their own area, the field stays in view.
    for (int i = 0; i < 30; ++i)
        s.app.settings().addRecent(s.path("many/r" + std::to_string(i) + (i == 29 ? "-with-a-name-that-needs-the-whole-width" : "")).string());
    ctx->Yield(2);
    ctx->ItemClick("//###Toolbar/##tb_repo");
    ctx->Yield(2);
    ImGuiWindow* popup = ctx->GetWindowByRef("//##Combo_00");
    GG_REQUIRE(popup != nullptr);
    GG_CHECK(popup->ScrollMax.y == 0.0f);
    GG_CHECK(popup->Size.y < ImGui::GetTextLineHeightWithSpacing() * 20.0f);
    GG_CHECK(ctx->ItemInfo("//##Combo_00/##tb_repo_filter").RectFull.Min.y >= popup->Pos.y);
    // The scrollbar of the rows does not clip the widest row.
    const ImGuiWindow* rowsWindow = nullptr;
    for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
        if (w->ParentWindow == popup && std::string(w->Name).find("recent_rows") != std::string::npos)
            rowsWindow = w;
    GG_REQUIRE(rowsWindow != nullptr);
    GG_CHECK(rowsWindow->ScrollMax.y > 0.0f);
    float widestNow = 0.0f;
    for (size_t i = 0; i < s.app.settings().data().recent.size(); ++i)
        widestNow = std::max(widestNow, ImGui::CalcTextSize(s.app.recentMenuText(i).c_str()).x);
    GG_REQUIRE(widestNow > ImGui::GetFontSize() * 16.0f);
    GG_CHECK(rowsWindow->WorkRect.GetWidth() >= widestNow);
    // Down on the last row goes to the first row.
    ImGuiID firstRow = 0, lastRow = 0;
    float top = FLT_MAX, bottom = -FLT_MAX;
    for (size_t i = 0; i < s.app.settings().data().recent.size(); ++i) {
        const ImGuiTestItemInfo info = ctx->ItemInfo(("//##Combo_00/###switch_" + std::to_string(i)).c_str(), ImGuiTestOpFlags_NoError);
        if (info.ID == 0)
            continue;
        if (info.RectFull.Min.y < top) {
            top = info.RectFull.Min.y;
            firstRow = info.ID;
        }
        if (info.RectFull.Min.y > bottom) {
            bottom = info.RectFull.Min.y;
            lastRow = info.ID;
        }
    }
    GG_REQUIRE(firstRow != 0 && lastRow != firstRow);
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->NavMoveTo(lastRow);
    ctx->Yield(2);
    GG_REQUIRE(ImGui::GetCurrentContext()->NavId == lastRow);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK(ImGui::GetCurrentContext()->NavId == firstRow);
    // Hover and Delete forget a row of the scroll area.
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    const size_t before = s.app.settings().data().recent.size();
    ctx->MouseMove("//##Combo_00/###switch_5");
    ctx->KeyPress(ImGuiKey_Delete);
    GG_CHECK(s.waitUntil([&] { return s.app.settings().data().recent.size() == before - 1; }, 5.0f));
    GG_REQUIRE(closePopups(ctx));

    // The Recent menu scrolls the same way: the field stays in view and the widest row is not clipped.
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    ctx->Yield(2);
    const ImGuiWindow* menu = ctx->GetWindowByRef("//###Menu_01");
    GG_REQUIRE(menu != nullptr);
    GG_CHECK(menu->ScrollMax.y == 0.0f);
    GG_CHECK(ctx->ItemInfo("//###Menu_01/##recent_filter").RectFull.Min.y >= menu->Pos.y);
    const ImGuiWindow* menuRows = nullptr;
    for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
        if (w->ParentWindow == menu && std::string(w->Name).find("recent_rows") != std::string::npos)
            menuRows = w;
    GG_REQUIRE(menuRows != nullptr);
    GG_CHECK(menuRows->ScrollMax.y > 0.0f);
    GG_CHECK(menuRows->WorkRect.GetWidth() >= widestNow);
    // Right on a row of the scroll area leaves the menu for the next top menu.
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->NavMoveTo("//###Menu_01/###recent_menu_6");
    ctx->Yield(2);
    ctx->KeyPress(ImGuiKey_RightArrow);
    ctx->Yield(3);
    GG_REQUIRE(ImGui::GetCurrentContext()->NavWindow != nullptr);
    GG_CHECK_STR_EQ(std::string(ImGui::GetCurrentContext()->NavWindow->Name), "##MainMenuBar");
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    ctx->Yield(2);
    // Hover and Delete forget a row here too.
    const size_t beforeMenu = s.app.settings().data().recent.size();
    ctx->MouseMove("//###Menu_01/###recent_menu_6");
    ctx->KeyPress(ImGuiKey_Delete);
    GG_CHECK(s.waitUntil([&] { return s.app.settings().data().recent.size() == beforeMenu - 1; }, 5.0f));
    GG_REQUIRE(closePopups(ctx));
}

GG_TEST("shell", "recent repositories: 300 recent repositories draw the Welcome list and the switcher within a frame budget")
{
    const fs::path repo = s.fixture(Recipe::Linear, "budget-repository");
    GG_REQUIRE(s.openRepository(repo));
    for (int i = 0; i < 300; ++i)
        s.app.settings().addRecent(s.path("budget/r" + std::to_string(i)).string());
    const auto& recent = s.app.settings().data().recent;
    GG_REQUIRE(recent.size() >= 300);
    const auto names = ggui::uniqueRecentNames(recent);
    const auto frameMs = [&](int frames) {
        const auto start = std::chrono::steady_clock::now();
        ctx->Yield(frames);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / frames;
    };
    // The switcher popup.
    ctx->ItemClick("//###Toolbar/##tb_repo");
    ctx->Yield(4);
    const double switcherMs = frameMs(10);
    ctx->LogInfo("switcher with %zu recents: %.2f ms for each frame", recent.size(), switcherMs);
    GG_CHECK(switcherMs < timeBudgetMs(60.0));
    GG_REQUIRE(closePopups(ctx));
    // The Welcome list.
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitIdle());
    ctx->Yield(4);
    const double welcomeMs = frameMs(10);
    ctx->LogInfo("Welcome with %zu recents: %.2f ms for each frame", recent.size(), welcomeMs);
    GG_CHECK(welcomeMs < timeBudgetMs(60.0));
    // The paths are missing, so a row can have the warning triangle before the name (GG-70).
    for (size_t i : {size_t(0), recent.size() - 1}) {
        const std::string text = s.app.recentRowText(i);
        GG_CHECK(text.rfind(names[i].text(), 0) == 0 || text.rfind(ICON_MS_WARNING " " + names[i].text(), 0) == 0);
    }
}

GG_TEST("shell", "recent repositories: each opening of the switcher shows the current row, also below the first rows")
{
    const fs::path last = s.fixture(Recipe::Linear, "zzz-sorts-last");
    GG_REQUIRE(s.openRepository(last));
    s.app.settings().data().recentOrder = ggui::RecentOrder::Alphabetical;
    for (int i = 0; i < 15; ++i)
        s.app.settings().addRecent(s.path("many/r" + std::to_string(i)).string());
    ctx->Yield(2);
    for (int opening = 0; opening < 3; ++opening) {
        ctx->ItemClick("//###Toolbar/##tb_repo");
        ctx->Yield(4);
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        const ImGuiWindow* popup = ctx->GetWindowByRef("//##Combo_00");
        GG_REQUIRE(popup != nullptr);
        const ImGuiWindow* rowsWindow = nullptr;
        for (const ImGuiWindow* w : g.Windows)
            if (w->ParentWindow == popup && std::string(w->Name).find("recent_rows") != std::string::npos)
                rowsWindow = w;
        GG_REQUIRE(rowsWindow != nullptr);
        GG_CHECK(rowsWindow->ScrollMax.y > 0.0f);
        const ImGuiTestItemInfo row = ctx->ItemInfo(g.NavId, ImGuiTestOpFlags_NoError);
        GG_REQUIRE(row.ID != 0);
        // The row shows whole (its item rect holds the spacing below the text).
        GG_CHECK(row.RectFull.Min.y >= rowsWindow->InnerRect.Min.y - 0.5f);
        GG_CHECK(row.RectFull.Min.y + ImGui::GetTextLineHeight() <= rowsWindow->InnerRect.Max.y + 0.5f);
        GG_REQUIRE(closePopups(ctx));
        // The next opening finds the list scrolled to the top, as after the user scrolled it there.
        ImGuiWindow* kept = ImGui::FindWindowByName(rowsWindow->Name);
        GG_REQUIRE(kept != nullptr);
        kept->Scroll.y = 0.0f;
        kept->ScrollTarget.y = FLT_MAX;
    }
}

GG_TEST("shell", "recent repositories: in the Recent menu the Left key closes the submenu and the Right key moves to the next top menu")
{
    const fs::path a = s.fixture(Recipe::Linear, "menu-keys-a");
    const fs::path b = s.fixture(Recipe::Linear, "menu-keys-b");
    for (const fs::path& repo : {a, b})
        GG_REQUIRE(s.openRepository(repo));
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->NavMoveTo("//###Menu_01/###recent_menu_1");
    ctx->Yield(2);
    GG_REQUIRE(g.OpenPopupStack.Size == 2);
    // Left closes the submenu only.
    ctx->KeyPress(ImGuiKey_LeftArrow);
    ctx->Yield(2);
    GG_CHECK(g.OpenPopupStack.Size == 1);
    // Right on a row leaves the menu for the next top menu, as it did with the former menu items.
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    ctx->MenuClick("//##MainMenuBar/Repository/Recent");
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->NavMoveTo("//###Menu_01/###recent_menu_1");
    ctx->Yield(2);
    ctx->KeyPress(ImGuiKey_RightArrow);
    ctx->Yield(3);
    GG_REQUIRE(g.NavWindow != nullptr);
    GG_CHECK_STR_EQ(std::string(g.NavWindow->Name), "##MainMenuBar");
    GG_CHECK_STR_EQ(std::string(ctx->ItemInfo(g.NavId, ImGuiTestOpFlags_NoError).DebugLabel), "Commit");
    GG_REQUIRE(closePopups(ctx));
}

GG_TEST("shell", "log level setting: stored as debug or trace, any other value is debug")
{
    using namespace ggui;
    GG_CHECK(!SettingsData{}.logTrace);
    GG_CHECK_STR_EQ(toJson(SettingsData{})["logLevel"].get<std::string>(), "debug");
    SettingsData d;
    d.logTrace = true;
    GG_CHECK_STR_EQ(toJson(d)["logLevel"].get<std::string>(), "trace");
    GG_CHECK(fromJson(toJson(d)).logTrace);
    GG_CHECK(!fromJson(toJson(SettingsData{})).logTrace);
    GG_CHECK(fromJson(nlohmann::json::parse(R"({"logLevel":"trace"})")).logTrace);
    GG_CHECK(!fromJson(nlohmann::json::parse(R"({"logLevel":"verbose"})")).logTrace);
    GG_CHECK(!fromJson(nlohmann::json::parse(R"({"logLevel":7})")).logTrace);
    GG_CHECK(!fromJson(nlohmann::json::parse(R"({})")).logTrace);
}

GG_TEST("shell", "log file: a debug message reaches the rotated file in the settings directory")
{
    using namespace ggui;
    // The test run sets GGUI_PREF_PATH to its own directory: the log folder is below it.
    const fs::path dir = logDirectory();
    GG_REQUIRE(dir == fs::path(s.root()) / "prefs" / "logs");
    openLogFile();
    spdlog::debug("log file test message 7f3a");
    spdlog::default_logger()->flush();
    bool found = false;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("ggui", 0) == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0)
            found = s.read(dir, name).find("log file test message 7f3a") != std::string::npos || found;
    }
    GG_CHECK(found);
    closeLogFile();
}

GG_TEST("shell", "log file: the open keeps the 5 latest log files")
{
    using namespace ggui;
    const fs::path dir = logDirectory();
    GG_REQUIRE(dir == fs::path(s.root()) / "prefs" / "logs");
    fs::create_directories(dir);
    // The dates have gaps: the sink alone does not delete such files.
    for (int year = 2001; year <= 2007; ++year)
        std::ofstream(dir / ("ggui_" + std::to_string(year) + "-01-01.log")) << "old\n";
    std::ofstream(dir / "other.log") << "keep\n";
    std::ofstream(dir / "ggui_crash.log") << "keep\n";
    openLogFile();
    closeLogFile();
    int kept = 0;
    for (const auto& entry : fs::directory_iterator(dir))
        kept += entry.path().filename().string().rfind("ggui_2", 0) == 0;
    GG_CHECK(kept == 5);
    GG_CHECK(fs::exists(dir / "ggui_crash.log"));
    GG_CHECK(!fs::exists(dir / "ggui_2003-01-01.log"));
    GG_CHECK(fs::exists(dir / "ggui_2004-01-01.log"));
    GG_CHECK(fs::exists(dir / "other.log"));
}

#ifndef _WIN32 // setenv and a POSIX path
GG_TEST("shell", "log file: an unwritable GGUI_LOG_FILE does not stop initLogging")
{
    using namespace ggui;
    setenv("GGUI_LOG_FILE", "/nonexistent-dir-gg93/x.log", 1);
    bool threw = false;
    try {
        initLogging(false);
    } catch (...) {
        threw = true;
    }
    unsetenv("GGUI_LOG_FILE");
    GG_CHECK(!threw);
    spdlog::warn("log after failed file sink 93c1");
    bool warned = false, logged = false;
    for (const auto& line : recentLogLines()) {
        warned = warned || line.find("cannot open GGUI_LOG_FILE") != std::string::npos;
        logged = logged || line.find("93c1") != std::string::npos;
    }
    GG_CHECK(warned);
    GG_CHECK(logged);
    initLogging(false); // a clean logger for the next tests
}
#endif

GG_TEST("shell", "Settings General tab: Log level combo and Open log folder button")
{
    s.app.openSettings();
    ctx->Yield(2);
    GG_CHECK(s.itemExists("//Settings/##settings_tabs/General/Log level##log_level"));
    GG_CHECK(s.itemExists("//Settings/##settings_tabs/General/**/Open log folder##open_log_dir"));
    // Choosing Trace sets the setting at once; Debug sets it back.
    s.comboSelect("//Settings/##settings_tabs/General/Log level##log_level", "Trace");
    ctx->Yield(2);
    GG_CHECK(s.app.settings().data().logTrace);
    s.comboSelect("//Settings/##settings_tabs/General/Log level##log_level", "Debug");
    ctx->Yield(2);
    GG_CHECK(!s.app.settings().data().logTrace);
}

GG_TEST("shell", "welcome rows: cached, rebuilt when a recent repository changes on disk")
{
    const fs::path gone = s.fixture(Recipe::WithRemote);
    const fs::path stays = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(gone));
    GG_REQUIRE(s.openRepository(stays));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitIdle());
    ctx->Yield(3);
    const unsigned built = s.app.welcomeRebuilds();
    GG_CHECK(built > 0);
    ctx->Yield(5);
    GG_CHECK_EQ(s.app.welcomeRebuilds(), built); // nothing changed: the rows are reused
    // The folder goes away; the next summary read (an open and a close) shows it.
    removeAll(gone); // fs::remove_all stops at git's read-only objects on mingw
    GG_REQUIRE(!fs::exists(gone));
    GG_REQUIRE(s.openRepository(stays));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    GG_REQUIRE(s.waitUntil([&] { return closed(s); }));
    GG_REQUIRE(s.waitUntil([&] { return s.app.recentRowText(1).find("missing") != std::string::npos; }));
    ctx->Yield(3);
    GG_CHECK(s.app.welcomeRebuilds() > built);
}

GG_TEST("shell", "two ggui processes: a save keeps the repositories that the other one added")
{
    using namespace ggui;
    const fs::path dir = s.root() / "prefs-shared";
    fs::create_directories(dir);
    // (On Windows the stored form has a drive.)
    const std::string old = normalizeRepoPath("/old"), fromA = normalizeRepoPath("/from-a"), fromB = normalizeRepoPath("/from-b");
    nlohmann::json stored;
    stored["recent"][0] = old;
    stored["repositories"][0]["path"] = old;
    std::ofstream(dir / "settings.json", std::ios::binary) << stored.dump();
    AsyncIo ioA, ioB;
    Settings a(ioA), b(ioB);
    const auto finish = [](AsyncIo& io) {
        io.flush();
        io.pump();
    };
    setEnv("GGUI_PREF_PATH", dir.string());
    a.load(nullptr);
    b.load(nullptr);
    setEnv("GGUI_PREF_PATH", (s.root() / "prefs").string());
    finish(ioA);
    finish(ioB);
    a.addRepository(fromA);
    a.addRecent(fromA);
    finish(ioA);
    b.addRepository(fromB);
    b.addRecent(fromB);
    b.removeRepository(old);
    finish(ioB);
    const SettingsData d = fromJson(nlohmann::json::parse(s.read(dir, "settings.json")));
    std::set<std::string> paths;
    for (const auto& e : d.repositories)
        paths.insert(e.path);
    GG_CHECK(paths == (std::set<std::string>{fromA, fromB}));
    GG_CHECK(std::set<std::string>(d.recent.begin(), d.recent.end()) == (std::set<std::string>{fromA, fromB, old}));
}

} // namespace ggtest
