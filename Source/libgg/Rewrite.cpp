#include "libgg/Rewrite.hpp"

#include "libgg/Conflicts.hpp"
#include "libgg/Files.hpp"
#include "libgg/Git2.hpp"
#include "libgg/GitRunner.hpp"
#include "libgg/Journal.hpp"
#include "libgg/Keep.hpp"
#include "libgg/Markers.hpp"
#include "libgg/Thread.hpp"

#include <git2/apply.h>
#include <git2/pack.h>
#include <git2/sys/index.h>
#include <git2/sys/mempack.h>
#include <git2/sys/odb_backend.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

namespace gg::rewrite {

namespace fs = std::filesystem;
using namespace gg::git2;

namespace {

constexpr std::uint32_t kModeLink = 0120000;
constexpr std::uint32_t kModeGitlink = 0160000;

std::string firstLine(const std::string& message)
{
    return message.substr(0, message.find('\n'));
}

std::atomic<std::uint64_t> g_computeCount{0};

} // namespace

std::uint64_t computeCount() { return g_computeCount.load(); }

namespace {

bool tplStarts(std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; }

std::vector<std::string_view> tplLines(std::string_view text)
{
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        out.push_back(text.substr(0, nl));
        if (nl == std::string_view::npos)
            break;
        text.remove_prefix(nl + 1);
    }
    return out;
}

// Every line commented out ("# line", "#" for an empty line).
std::string tplCommentOut(std::string_view message)
{
    std::string out;
    for (std::string_view line : tplLines(message)) {
        out += '#';
        if (!line.empty()) {
            out += ' ';
            out += line;
        }
        out += '\n';
    }
    return out;
}

} // namespace

std::string cleanupMessage(std::string_view message)
{
    std::string out;
    int pendingBlank = 0;
    for (std::string_view line : tplLines(message)) {
        if (tplStarts(line, "#"))
            continue;
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r' || line.back() == '\n'))
            line.remove_suffix(1);
        if (line.empty()) {
            ++pendingBlank;
            continue;
        }
        if (pendingBlank && !out.empty())
            out += '\n';
        pendingBlank = 0;
        out += line;
        out += '\n';
    }
    return out;
}

std::string squashTemplate(const std::string& base, const std::vector<std::pair<std::string, Step::Fold>>& members)
{
    struct Entry {
        std::string message;
        bool kept = true;
        bool commentSubject = false;
    };
    std::vector<Entry> entries;
    entries.push_back({base, true, false});
    bool seenSquash = false;
    for (const auto& [message, fold] : members) {
        const bool fixupish = tplStarts(message, "squash!") || tplStarts(message, "fixup!");
        if (fold == Step::Fold::Squash) {
            seenSquash = true;
            entries.push_back({message, true, fixupish || tplStarts(message, "amend!")});
        } else if (fold == Step::Fold::UseSource) {
            // fixup -C/-c replaces the messages so far unless a squash already combined them.
            if (!seenSquash)
                for (auto& e : entries)
                    e.kept = false;
            entries.push_back({message, true, tplStarts(message, "amend!") || (seenSquash && fixupish)});
        } else {
            entries.push_back({message, false, false});
        }
    }
    // Git's "#2", "#3", ... (the first message has its own wording).
    auto ordinal = [](size_t n) { return "#" + std::to_string(n); };
    const std::string c = "#";
    std::string out = c + " This is a combination of " + std::to_string(entries.size()) + " commits.\n";
    for (size_t k = 0; k < entries.size(); ++k) {
        const Entry& e = entries[k];
        if (k > 0)
            out += '\n';
        if (e.kept)
            out += k == 0 ? c + " This is the 1st commit message:\n\n" : c + " This is the commit message " + ordinal(k + 1) + ":\n\n";
        else
            out += c + " The " + (k == 0 ? std::string("1st commit message") : "commit message " + ordinal(k + 1)) + " will be skipped:\n\n";
        std::string message = e.message;
        if (message.empty() || message.back() != '\n')
            message += '\n';
        if (!e.kept) {
            out += tplCommentOut(message);
        } else if (e.commentSubject) {
            const size_t nl = message.find('\n');
            out += tplCommentOut(std::string_view(message).substr(0, nl + 1));
            out += message.substr(nl + 1);
        } else {
            out += message;
        }
    }
    return out;
}

struct Rewriter::Impl {
    Repository repo;
    git_odb_backend* mempack = nullptr; // owned by the odb
    fs::path cwd;
    bool bare = false;
    std::string zero;
    gg::conflicts::Cache conflictCache; // memory only
    std::optional<Identity> identity; // one for all commits of a rewrite
    std::vector<std::string> created;  // by the last compute(), parents first

    // ---- helpers ------------------------------------------------------------------------------
    Commit commit(const std::string& id) { return lookupCommit(repo.get(), fromHexOrThrow(id)); }

    std::string treeOf(const std::string& commitId) { return toHex(*git_commit_tree_id(commit(commitId).get())); }

    std::string emptyTree()
    {
        git_treebuilder* raw = nullptr;
        check(git_treebuilder_new(&raw, repo.get(), nullptr), "git_treebuilder_new");
        TreeBuilder builder(raw);
        git_oid out;
        check(git_treebuilder_write(&out, builder.get()), "git_treebuilder_write");
        return toHex(out);
    }

    std::string blobText(const git_oid& id)
    {
        Blob b = lookupBlob(repo.get(), id);
        return blobContent(b.get());
    }

    bool isBinary(const git_oid& id)
    {
        Blob b = lookupBlob(repo.get(), id);
        return git_blob_is_binary(b.get()) != 0;
    }

    // "<7-hex short id> <first line of the message>", for conflict-side labels (CONF-SIDE-LABELS).
    std::string commitLabel(const std::string& id)
    {
        if (id.empty())
            return {};
        return id.substr(0, 7) + " " + firstLine(commitMessage(commit(id).get()));
    }

    // Whole-file term labels for a mergeTrees() text conflict: parsed labels already on the
    // conflicted inputs (gg::markers::termLabels), overridden for any input that is a plain file
    // by the commit it came from ("<short id> <subject>"). A side whose tree isn't tied to one
    // commit (a growing squash/merge result) passes an empty id and is simply left unlabelled.
    std::map<std::string, std::string> conflictTermLabels(const std::string& baseText, const std::string& baseCommit,
        const std::string& oursText, const std::string& oursCommit, const std::string& theirsText,
        const std::string& theirsCommit)
    {
        std::map<std::string, std::string> labels;
        auto addParsed = [&](const std::string& text) {
            if (gg::markers::isConflicted(text)) {
                auto parsed = gg::markers::termLabels(text);
                labels.insert(parsed.begin(), parsed.end());
            }
        };
        addParsed(baseText);
        addParsed(oursText);
        addParsed(theirsText);
        // Plain-input commit labels win over parsed ones for the same content.
        auto addPlain = [&](const std::string& text, const std::string& id) {
            if (!gg::markers::isConflicted(text) && !id.empty())
                labels[text] = commitLabel(id);
        };
        addPlain(baseText, baseCommit);
        addPlain(oursText, oursCommit);
        addPlain(theirsText, theirsCommit);
        return labels;
    }

    git_oid writeBlob(const std::string& content)
    {
        git_oid id;
        check(git_blob_create_from_buffer(&id, repo.get(), content.data(), content.size()), "git_blob_create_from_buffer");
        return id;
    }

    // A merge result as a blob. A conflict with the same value (§7.3, exact) as an input keeps
    // that input's bytes (labels, marker length, layout) rather than new ones; theirs first, the
    // commit's own old file.
    git_oid writeMerged(const std::string& merged, const git_oid& ours, const std::string& oursText,
        const git_oid& theirs, const std::string& theirsText)
    {
        if (gg::markers::isConflicted(merged)) {
            if (gg::markers::isConflicted(theirsText) && gg::markers::sameValue(merged, theirsText))
                return theirs;
            if (gg::markers::isConflicted(oursText) && gg::markers::sameValue(merged, oursText))
                return ours;
        }
        return writeBlob(merged);
    }

    // A tree with the source's change restricted to (or excluding) some paths, against `base`.
    std::string filteredChange(const std::string& baseTree, const std::string& sourceTree, const std::vector<std::string>& only)
    {
        Tree base = lookupTree(repo.get(), fromHexOrThrow(baseTree));
        Tree source = lookupTree(repo.get(), fromHexOrThrow(sourceTree));
        git_diff* rawDiff = nullptr;
        check(git_diff_tree_to_tree(&rawDiff, repo.get(), base.get(), source.get(), nullptr), "git_diff_tree_to_tree");
        Diff diff(rawDiff);
        auto selected = [&](const std::string& path) {
            return std::any_of(only.begin(), only.end(), [&](const std::string& p) { return path == p || path.rfind(p + "/", 0) == 0; });
        };
        std::vector<git_tree_update> updates;
        std::vector<std::string> keep; // path storage
        keep.reserve(git_diff_num_deltas(diff.get()) * 2);
        for (size_t i = 0; i < git_diff_num_deltas(diff.get()); ++i) {
            const git_diff_delta* d = git_diff_get_delta(diff.get(), i);
            const std::string path = d->new_file.path; // set for every delta (old == new unless renamed)
            if (!selected(path))
                continue;
            keep.push_back(path);
            git_tree_update u{};
            u.path = keep.back().c_str();
            if (d->status == GIT_DELTA_DELETED) {
                u.action = GIT_TREE_UPDATE_REMOVE;
            } else {
                u.action = GIT_TREE_UPDATE_UPSERT;
                u.id = d->new_file.id;
                u.filemode = static_cast<git_filemode_t>(d->new_file.mode);
            }
            updates.push_back(u);
        }
        git_oid out;
        check(git_tree_create_updated(&out, repo.get(), base.get(), updates.size(), updates.data()), "git_tree_create_updated");
        return toHex(out);
    }

    // Three-way merge of trees with first-class text conflicts (see the header).
    // `oursCommit`/`baseCommit`: the commit `oursTree`/`baseTree` came from, when it is a single
    // commit's tree (not a growing squash/merge accumulator) — used only to label plain-file
    // conflict sides (CONF-SIDE-LABELS). `sourceCommit` is always the commit `theirsTree` came
    // from and doubles as its label source.
    std::string mergeTrees(const std::string& baseTree, const std::string& oursTree, const std::string& theirsTree,
        const std::string& stepKey, const std::string& sourceCommit, const Plan& plan, Result& result,
        const std::string& oursCommit = {}, const std::string& baseCommit = {})
    {
        if (oursTree == baseTree)
            return theirsTree;
        if (theirsTree == baseTree || theirsTree == oursTree)
            return oursTree;
        Tree base = lookupTree(repo.get(), fromHexOrThrow(baseTree));
        Tree ours = lookupTree(repo.get(), fromHexOrThrow(oursTree));
        Tree theirs = lookupTree(repo.get(), fromHexOrThrow(theirsTree));
        git_merge_options opts = GIT_MERGE_OPTIONS_INIT;
        opts.flags = GIT_MERGE_FIND_RENAMES;
        git_index* rawIndex = nullptr;
        check(git_merge_trees(&rawIndex, repo.get(), base.get(), ours.get(), theirs.get(), &opts), "git_merge_trees");
        Index index(rawIndex);
        const git_oid sourceOid = fromHexOrThrow(sourceCommit);
        const std::string subject = firstLine(commitMessage(commit(sourceCommit).get()));

        // 1. Conflicts reported by libgit2.
        struct Conflict {
            std::optional<git_index_entry> anc, ours, theirs;
            std::string ancPath, oursPath, theirsPath;
        };
        std::vector<Conflict> conflicts;
        if (git_index_has_conflicts(index.get())) {
            git_index_conflict_iterator* rawIt = nullptr;
            check(git_index_conflict_iterator_new(&rawIt, index.get()), "git_index_conflict_iterator_new");
            const git_index_entry *a = nullptr, *o = nullptr, *t = nullptr;
            int nextRc;
            while ((nextRc = git_index_conflict_next(&a, &o, &t, rawIt)) == 0) {
                Conflict c;
                if (a) {
                    c.anc = *a;
                    c.ancPath = a->path;
                }
                if (o) {
                    c.ours = *o;
                    c.oursPath = o->path;
                }
                if (t) {
                    c.theirs = *t;
                    c.theirsPath = t->path;
                }
                conflicts.push_back(std::move(c));
            }
            git_index_conflict_iterator_free(rawIt);
            if (nextRc != GIT_ITEROVER)
                check(nextRc, "git_index_conflict_next");
        }
        // Paths involved in rename conflicts (libgit2 records them as NAME entries).
        std::set<std::string> renamePaths;
        for (size_t i = 0; i < git_index_name_entrycount(index.get()); ++i) {
            const git_index_name_entry* n = git_index_name_get_byindex(index.get(), i);
            for (const char* p : {n->ancestor, n->ours, n->theirs})
                if (p)
                    renamePaths.insert(p);
        }
        auto addEntry = [&](const std::string& path, const git_oid& id, std::uint32_t mode) {
            git_index_entry e{};
            e.path = path.c_str();
            e.id = id;
            e.mode = mode;
            check(git_index_add(index.get(), &e), "git_index_add");
        };
        for (const auto& c : conflicts) {
            const std::string path = c.ours ? c.oursPath : c.theirs ? c.theirsPath : c.ancPath;
            for (const std::string* p : {&c.ancPath, &c.oursPath, &c.theirsPath})
                if (!p->empty())
                    git_index_conflict_remove(index.get(), p->c_str());
            git_error_clear();
            // Rename conflicts are decided per rename (below), not per path.
            if (renamePaths.count(c.ancPath) || renamePaths.count(c.oursPath) || renamePaths.count(c.theirsPath))
                continue;
            // Kind of conflict (an index conflict has one path for all its stages; renames were
            // taken out above).
            std::string kind;
            if (!c.ours || !c.theirs)
                kind = "modify/delete";
            else if (c.ours->mode == kModeLink || c.theirs->mode == kModeLink)
                kind = "symlink";
            else if (c.ours->mode == kModeGitlink || c.theirs->mode == kModeGitlink)
                kind = "submodule";
            else if (isBinary(c.ours->id) || isBinary(c.theirs->id) || (c.anc && isBinary(c.anc->id)))
                kind = "binary";
            else if (const std::string why = gg::conflicts::ineligibleReason(repo.get(), &sourceOid, path); !why.empty())
                kind = why;
            else if (c.ours->mode != c.theirs->mode && (!c.anc || (c.anc->mode != c.ours->mode && c.anc->mode != c.theirs->mode)))
                kind = "mode"; // both sides changed the mode differently (or added it differently)
            const std::string key = NonTextConflict::key(stepKey, path);
            const auto decided = plan.resolutions.find(key);
            if (!kind.empty() && (decided == plan.resolutions.end() || (kind == "mode" && !decided->second.mode))) {
                NonTextConflict n;
                n.step = stepKey;
                n.commit = sourceCommit;
                n.subject = subject;
                n.path = path;
                n.kind = kind;
                n.hasBase = c.anc.has_value();
                n.hasOurs = c.ours.has_value();
                n.hasTheirs = c.theirs.has_value();
                n.oursMode = c.ours ? c.ours->mode : 0;
                n.theirsMode = c.theirs ? c.theirs->mode : 0;
                result.unresolved.push_back(n);
            }
            if (kind.empty() || kind == "mode") {
                // Text: first-class conflict through the marker algebra.
                // The mode: the decision, or the side that changed it.
                std::uint32_t mode = c.ours->mode;
                if (kind == "mode")
                    mode = decided != plan.resolutions.end() && decided->second.mode ? *decided->second.mode : c.theirs->mode;
                else if (c.anc && c.ours->mode == c.anc->mode)
                    mode = c.theirs->mode;
                const std::string oursText = blobText(c.ours->id), theirsText = blobText(c.theirs->id);
                const std::string baseText = c.anc ? blobText(c.anc->id) : std::string();
                auto textOptions = gg::conflicts::writeOptions(repo.get(), path);
                textOptions.termLabels = conflictTermLabels(baseText, baseCommit, oursText, oursCommit, theirsText, sourceCommit);
                const std::string merged = gg::markers::mergeFiles(baseText, oursText, theirsText, textOptions);
                addEntry(path, writeMerged(merged, c.ours->id, oursText, c.theirs->id, theirsText), mode);
                continue;
            }
            // Non-text: the decision, or a provisional one (the replayed side) to go on.
            const Resolution r = decided != plan.resolutions.end() ? decided->second : Resolution{Choice::Theirs, {}, {}};
            // (Only mode conflicts carry a chosen mode, and they are merged as text above.)
            auto take = [&](const std::optional<git_index_entry>& e) {
                if (e)
                    addEntry(path, e->id, e->mode);
            };
            switch (r.choice) {
            case Choice::Ours: take(c.ours); break;
            case Choice::Theirs: take(c.theirs); break;
            case Choice::Base: take(c.anc); break;
            case Choice::Delete: break;
            case Choice::File: {
                const auto text = readFile(r.file);
                if (!text)
                    throw std::runtime_error("cannot read " + r.file);
                const std::uint32_t mode = c.theirs ? c.theirs->mode : c.ours ? c.ours->mode : 0100644;
                addEntry(path, writeBlob(*text), mode);
                break;
            }
            }
        }

        // Rename conflicts: one decision per renamed file (keep side A's name, side B's, the
        // base, or none).
        auto treeEntry = [&](git_tree* t, const char* p) -> std::optional<std::pair<git_oid, std::uint32_t>> {
            if (!p)
                return std::nullopt;
            git_tree_entry* raw = nullptr;
            if (git_tree_entry_bypath(&raw, t, p) != 0) {
                git_error_clear();
                return std::nullopt;
            }
            TreeEntry e(raw);
            return std::make_pair(*git_tree_entry_id(e.get()), static_cast<std::uint32_t>(git_tree_entry_filemode(e.get())));
        };
        for (size_t i = 0; i < git_index_name_entrycount(index.get()); ++i) {
            const git_index_name_entry* n = git_index_name_get_byindex(index.get(), i);
            const std::string anc = n->ancestor ? n->ancestor : (n->ours ? n->ours : n->theirs);
            const std::string key = NonTextConflict::key(stepKey, anc);
            const auto decided = plan.resolutions.find(key);
            if (decided == plan.resolutions.end()) {
                NonTextConflict nt;
                nt.step = stepKey;
                nt.commit = sourceCommit;
                nt.subject = subject;
                nt.path = anc;
                nt.kind = "rename";
                nt.hasBase = n->ancestor != nullptr;
                nt.hasOurs = n->ours != nullptr;
                nt.hasTheirs = n->theirs != nullptr;
                nt.oursPath = n->ours ? n->ours : "";
                nt.theirsPath = n->theirs ? n->theirs : "";
                result.unresolved.push_back(nt);
            }
            const Resolution r = decided != plan.resolutions.end() ? decided->second : Resolution{Choice::Theirs, {}, {}};
            for (const char* p : {n->ancestor, n->ours, n->theirs})
                if (p) {
                    for (const int rc : {git_index_remove_bypath(index.get(), p), git_index_conflict_remove(index.get(), p)})
                        if (rc != GIT_ENOTFOUND)
                            check(rc, "remove conflicted path");
                }
            git_error_clear();
            std::optional<std::pair<git_oid, std::uint32_t>> keep;
            std::string where;
            switch (r.choice) {
            case Choice::Ours: keep = treeEntry(ours.get(), n->ours); where = n->ours ? n->ours : ""; break;
            case Choice::Theirs: keep = treeEntry(theirs.get(), n->theirs); where = n->theirs ? n->theirs : ""; break;
            case Choice::Base: keep = treeEntry(base.get(), n->ancestor); where = anc; break;
            case Choice::Delete:
            case Choice::File: break; // renames offer no file from disk
            }
            if (keep && !where.empty())
                addEntry(where, keep->first, keep->second);
        }

        // 2. Files both sides changed and libgit2 merged cleanly: when any version holds
        //    first-class regions, merge them with the algebra instead (no nesting). With
        //    gg.sameChange=keep, also where Git's same-change rule alone made the merge clean:
        //    the algebra keeps those hunks a conflict.
        auto changedPaths = [&](git_tree* a, git_tree* b) {
            git_diff* raw = nullptr;
            check(git_diff_tree_to_tree(&raw, repo.get(), a, b, nullptr), "git_diff_tree_to_tree");
            Diff d(raw);
            std::set<std::string> out;
            for (size_t i = 0; i < git_diff_num_deltas(d.get()); ++i) {
                const git_diff_delta* delta = git_diff_get_delta(d.get(), i);
                // Like the conflict path: a gitlink has no blob here, and a symlink is no text.
                const auto isSpecial = [](unsigned m) { return m == GIT_FILEMODE_COMMIT || m == GIT_FILEMODE_LINK; };
                if (delta->status == GIT_DELTA_MODIFIED && !isSpecial(delta->old_file.mode) && !isSpecial(delta->new_file.mode))
                    out.insert(delta->new_file.path);
            }
            return out;
        };
        const auto oursChanged = changedPaths(base.get(), ours.get());
        const auto theirsChanged = changedPaths(base.get(), theirs.get());
        for (const auto& path : oursChanged) {
            if (!theirsChanged.count(path))
                continue;
            const git_index_entry* merged = git_index_get_bypath(index.get(), path.c_str(), 0);
            if (!merged)
                continue;
            auto entryOf = [&](git_tree* t) { // modified on both sides: in all three trees
                git_tree_entry* raw = nullptr;
                check(git_tree_entry_bypath(&raw, t, path.c_str()), "git_tree_entry_bypath");
                TreeEntry e(raw);
                return *git_tree_entry_id(e.get());
            };
            const git_oid b = entryOf(base.get());
            const git_oid o = entryOf(ours.get());
            const git_oid t = entryOf(theirs.get());
            if (isBinary(o) || isBinary(t) || !gg::conflicts::eligible(repo.get(), &sourceOid, path))
                continue;
            const std::string bt = blobText(b), ot = blobText(o), tt = blobText(t);
            auto options = gg::conflicts::writeOptions(repo.get(), path);
            options.termLabels = conflictTermLabels(bt, baseCommit, ot, oursCommit, tt, sourceCommit);
            const std::uint32_t mode = merged->mode;
            if (!gg::markers::isConflicted(bt) && !gg::markers::isConflicted(ot) && !gg::markers::isConflicted(tt)) {
                if (options.sameChangeResolves)
                    continue;
                // Only when the same-change rule is the difference: where the algebra's own diff
                // disagrees with libgit2's (a conflict either way), libgit2's clean merge stands.
                auto accept = options;
                accept.sameChangeResolves = true;
                if (gg::markers::isConflicted(gg::markers::mergeFiles(bt, ot, tt, accept)))
                    continue;
                const std::string kept = gg::markers::mergeFiles(bt, ot, tt, options);
                if (gg::markers::isConflicted(kept))
                    addEntry(path, writeBlob(kept), mode);
                continue;
            }
            addEntry(path, writeMerged(gg::markers::mergeFiles(bt, ot, tt, options), o, ot, t, tt), mode);
        }
        git_oid out;
        check(git_index_write_tree_to(&out, index.get(), repo.get()), "git_index_write_tree_to");
        return toHex(out);
    }

    // `committedAt`: keep that committer date (the committer is still the current user).
    std::string createCommit(const std::vector<std::string>& parents, const std::string& tree, const std::string& message,
        const git_signature* author, const git_time* committedAt = nullptr)
    {
        if (!identity)
            identity = currentIdentity(repo.get());
        const git_signature* committer = identity->committer.get();
        Signature dated;
        if (committedAt) {
            git_signature* raw = nullptr;
            check(git_signature_new(&raw, committer->name, committer->email, committedAt->time, committedAt->offset),
                "git_signature_new");
            dated.reset(raw);
            committer = raw;
        }
        std::vector<Commit> parentCommits;
        std::vector<const git_commit*> ptrs;
        for (const auto& p : parents) {
            parentCommits.push_back(commit(p));
            ptrs.push_back(parentCommits.back().get());
        }
        Tree t = lookupTree(repo.get(), fromHexOrThrow(tree));
        git_oid id;
        check(git_commit_create(&id, repo.get(), nullptr, author ? author : identity->author.get(), committer, nullptr,
                  message.c_str(), t.get(), ptrs.size(), ptrs.data()),
            "git_commit_create");
        created.push_back(toHex(id));
        return created.back();
    }

    // Makes every created commit again with a signature (parents first) and puts the new ids into `result`.
    // The objects must be on disk. Throws when git cannot sign.
    void signCreated(Result& result, const gg::CancelToken& cancel)
    {
        std::map<std::string, std::string> signedAs;
        const auto now = [&](std::string& id) {
            if (const auto it = signedAs.find(id); it != signedAs.end())
                id = it->second;
        };
        for (const std::string& id : created) {
            throwIfCancelled(cancel);
            const Commit c = commit(id);
            const git_signature* author = git_commit_author(c.get());
            const git_signature* committer = git_commit_committer(c.get());
            const auto date = [](const git_signature* s) {
                const int offset = std::abs(s->when.offset);
                char zone[8];
                std::snprintf(zone, sizeof zone, "%c%02d%02d", s->when.offset < 0 ? '-' : '+', offset / 60 % 100, offset % 60);
                return "@" + std::to_string(s->when.time) + " " + zone;
            };
            RunRequest request;
            request.args = {"git", "-c", "i18n.commitEncoding=UTF-8", "commit-tree", "-S"};
            for (unsigned i = 0; i < git_commit_parentcount(c.get()); ++i) {
                std::string parent = toHex(*git_commit_parent_id(c.get(), i));
                now(parent);
                request.args.insert(request.args.end(), {"-p", parent});
            }
            request.args.insert(request.args.end(), {"-F", "-", toHex(*git_commit_tree_id(c.get()))});
            request.cwd = cwd;
            request.input = commitMessage(c.get());
            request.cancel = cancel;
            request.env = {{"GIT_AUTHOR_NAME", author->name}, {"GIT_AUTHOR_EMAIL", author->email}, {"GIT_AUTHOR_DATE", date(author)},
                {"GIT_COMMITTER_NAME", committer->name}, {"GIT_COMMITTER_EMAIL", committer->email}, {"GIT_COMMITTER_DATE", date(committer)}};
            const RunResult r = run(request);
            if (r.cancelled)
                throw gg::Cancelled{};
            if (!r.ok())
                throw std::runtime_error("cannot sign the rewritten commits: " + r.message());
            signedAs[id] = trim(r.out);
        }
        for (auto* ids : {&result.mapping, &result.rewritten, &result.steps})
            for (auto& [key, id] : *ids)
                now(id);
        for (auto* ids : {&result.keepExtra, &result.conflicted, &result.resolved})
            for (auto& id : *ids)
                now(id);
        for (auto& move : result.moves)
            now(move.newId);
        now(result.headAfter);
    }
};

Rewriter::Rewriter(const fs::path& repoDir) : m(std::make_unique<Impl>())
{
    assertNotUiThread("Rewriter");
    m->repo = openRepository(repoDir);
    git_odb* odb = nullptr;
    check(git_repository_odb(&odb, m->repo.get()), "git_repository_odb");
    Odb owned(odb);
    check(git_mempack_new(&m->mempack), "git_mempack_new");
    check(git_odb_add_backend(odb, m->mempack, 999), "git_odb_add_backend");
    m->bare = git_repository_is_bare(m->repo.get()) == 1;
    m->cwd = m->bare ? fs::path(git_repository_path(m->repo.get())) : fs::path(git_repository_workdir(m->repo.get()));
    m->zero = std::string(hexSize(oidType(m->repo.get())), '0');
}

Rewriter::~Rewriter() = default;

git_repository* Rewriter::repository() { return m->repo.get(); }

Result Rewriter::compute(const Plan& plan, const gg::CancelToken& cancel)
{
    assertNotUiThread("Rewriter::compute");
    ++g_computeCount;
    m->created.clear();
    Result result;
    try {
        std::map<std::string, std::string> byKey;     // step key → new commit
        // New commit → the original commit it replays: conflict labels name that one, since a
        // new commit's id depends on the time it was made (a preview and the real run differ).
        std::map<std::string, std::string> originalOf;
        std::map<std::string, std::string> newOf(plan.replaced.begin(), plan.replaced.end()); // original → new
        std::set<std::string> droppedSet(plan.dropped.begin(), plan.dropped.end());
        std::string currentKey; // the step being built (a redirect never points a step at itself)
        std::map<std::string, std::string> droppedParent; // memo: dropped commit → first parent ("" for a root)
        // Iterative: a long run of dropped commits must not recurse once per commit.
        auto resolve = [&](std::string ref, std::vector<std::string>* chain = nullptr) -> std::string {
            for (;;) {
                if (ref.rfind("=", 0) == 0)
                    return ref.substr(1);
                if (auto r = plan.parentRedirect.find(ref); r != plan.parentRedirect.end() && r->second != currentKey)
                    if (auto it = byKey.find(r->second); it != byKey.end())
                        return it->second;
                if (auto it = byKey.find(ref); it != byKey.end())
                    return it->second;
                if (auto it = newOf.find(ref); it != newOf.end())
                    return it->second;
                if (!droppedSet.count(ref))
                    return ref;
                auto memo = droppedParent.find(ref);
                if (memo == droppedParent.end()) {
                    Commit c = m->commit(ref);
                    memo = droppedParent.emplace(ref, git_commit_parentcount(c.get()) == 0 ? std::string() : toHex(*git_commit_parent_id(c.get(), 0))).first;
                }
                if (memo->second.empty())
                    return std::string();
                if (chain)
                    chain->push_back(ref);
                ref = memo->second;
            }
        };

        struct Pending {
            std::string key;
            std::string source;              // "" for Empty and amending steps
            std::vector<std::string> squashed;
            std::vector<std::string> parents;
            std::string tree;
            std::string message;
            std::optional<Person> author;
            bool unchanged = false;
            bool mapSource = true;
            bool ownAuthor = false;          // a revert: the current user, not the source's author
            std::vector<std::string> contributors; // original commits whose changes it holds
            std::string dateFrom;            // keepCommitterDate: the commit whose date it keeps
            std::string alsoKey;             // a dropped head's step: it names this amended commit
            std::string amended;             // an amending step: the commit it starts from
            std::string base;                // a dropped head's group: the amended commit's message
            std::vector<std::pair<std::string, Step::Fold>> members; // a dropped head's group: folded messages
            bool editor = false;             // a dropped head's group: git opens an editor (squash or fixup -c)
        };
        std::optional<Pending> pending;
        std::map<std::string, std::vector<std::string>> contributorsOf; // new commit → its originals
        std::map<std::string, std::string> reported; // Result::rewritten entries that differ from mapping
        std::set<std::string> produced; // commits that a kept step made or kept: the only ones a fixup may amend
        std::set<std::string> droppedPicks; // picks dropped as empty: in mapping (for branch moves), not reported
        auto originallyEmpty = [&](const std::string& id) {
            Commit c = m->commit(id);
            const std::string base = git_commit_parentcount(c.get()) > 0 ? m->treeOf(toHex(*git_commit_parent_id(c.get(), 0))) : m->emptyTree();
            return toHex(*git_commit_tree_id(c.get())) == base;
        };
        auto becameEmpty = [&] {
            return !pending->unchanged && !pending->contributors.empty() && pending->parents.size() <= 1
                && pending->tree == (pending->parents.empty() ? m->emptyTree() : m->treeOf(pending->parents.front()))
                && !std::all_of(pending->contributors.begin(), pending->contributors.end(), originallyEmpty);
        };
        auto flush = [&] {
            if (!pending)
                return;
            // A commit that becomes empty: its change is already in its new parent.
            if (becameEmpty()) {
                // A group (squash/fixup members) is never dropped: git stops at the member that empties
                // it, and `--continue` keeps an empty commit.
                const bool group = !pending->squashed.empty();
                BecameEmpty e{pending->key, pending->source, firstLine(pending->message), !group && plan.emptied == Emptied::Drop, group};
                result.becameEmpty.push_back(e);
                if (e.dropped) {
                    // Left out: what comes after goes onto the parent. Git does not report a dropped
                    // pick to post-rewrite, but it reports a squashed member as rewritten to the parent.
                    const std::string parent = pending->parents.empty() ? std::string() : pending->parents.front();
                    byKey[pending->key] = parent;
                    result.steps[pending->key] = parent;
                    std::vector<std::string> gone = pending->squashed;
                    if (!pending->source.empty() && pending->mapSource) {
                        if (parent.empty())
                            gone.push_back(pending->source);
                        else
                        {
                            newOf[pending->source] = parent;
                            droppedPicks.insert(pending->source);
                        }
                    }
                    for (const auto& sq : gone) {
                        droppedSet.insert(sq);
                        if (!parent.empty())
                            reported[sq] = parent;
                    }
                    pending.reset();
                    return;
                }
            }
            std::string id;
            if (pending->unchanged) {
                id = pending->source;
            } else {
                Signature authorSig;
                const git_signature* author = nullptr;
                if (pending->author) {
                    git_signature* raw = nullptr;
                    check(git_signature_new(&raw, pending->author->name.c_str(), pending->author->email.c_str(),
                              pending->author->time, pending->author->offset),
                        "git_signature_new");
                    authorSig.reset(raw);
                    author = authorSig.get();
                } else if (!pending->source.empty() && !pending->ownAuthor) {
                    Commit c = m->commit(pending->source);
                    authorSig = commitAuthor(c.get());
                    author = authorSig.get();
                }
                std::optional<git_time> committedAt;
                if (plan.keepCommitterDate && !pending->dateFrom.empty())
                    committedAt = git_commit_committer(m->commit(pending->dateFrom).get())->when;
                id = m->createCommit(pending->parents, pending->tree, pending->message, author,
                    committedAt ? &*committedAt : nullptr);
            }
            byKey[pending->key] = id;
            produced.insert(id);
            if (!pending->alsoKey.empty())
                byKey[pending->alsoKey] = result.steps[pending->alsoKey] = id;
            if (id != pending->source)
                originalOf[id] = pending->source; // "" for a commit with no original: no label
            if (!pending->unchanged && !pending->contributors.empty())
                contributorsOf[id] = pending->contributors;
            if (!pending->source.empty() && id != pending->source && pending->mapSource)
                newOf[pending->source] = id;
            if (pending->unchanged && plan.reportUnchanged && pending->mapSource && !plan.unreported.count(pending->source))
                reported[pending->source] = id;
            // A squashed commit leaves its place: what pointed at it goes to its first parent's
            // replacement (for a squash into the parent that is this very commit). Git's
            // post-rewrite reports it as rewritten to the squash result.
            for (const auto& sq : pending->squashed) {
                droppedSet.insert(sq);
                reported[sq] = id;
            }
            result.steps[pending->key] = id;
            pending.reset();
        };

        for (const Step& step : plan.steps) {
            gg::throwIfCancelled(cancel);
            const std::string key = step.key.empty() ? step.source : step.key;
            if (step.kind == Step::Kind::Squash) {
                if (!pending)
                    throw std::runtime_error("squash without a commit to squash into");
                // A head pick that is empty at pick time is dropped (--empty=drop); the fixup then amends
                // the commit before it, as git does. That commit must come from a kept step of the list:
                // never the onto commit, nor the parent of an earlier dropped pick.
                const bool emptyHead = pending->squashed.empty() && becameEmpty();
                const bool droppedHead = emptyHead && plan.emptied == Emptied::Drop;
                // Git 2.56 (--empty=stop) stops on an empty head pick of a group, as on a plain pick: ask.
                if (emptyHead && !droppedHead && !step.amend) // (with amend, flush() below reports it)
                    result.becameEmpty.push_back({pending->key, pending->source, firstLine(pending->message), false, false});
                if (step.amend || droppedHead) {
                    // Finish the previous commit, then amend it (the result gets this key).
                    const std::string previous = pending->key;
                    std::vector<std::string> contributors = pending->contributors;
                    const std::string dateFrom = pending->dateFrom;
                    flush();
                    const std::string target = byKey.at(previous);
                    if (target.empty() || (droppedHead && !produced.count(target)))
                        // Git folds the group into the onto commit then; ggui does not rewrite a commit outside the range (GG-161).
                        throw std::runtime_error("nothing to amend: every commit before it was dropped. Git would fold it into "
                                                 "the onto commit, which is outside the rebase. Make it a pick, or keep empty commits.");
                    Commit t = m->commit(target);
                    Pending p;
                    p.key = key;
                    for (unsigned i = 0; i < git_commit_parentcount(t.get()); ++i)
                        p.parents.push_back(toHex(*git_commit_parent_id(t.get(), i)));
                    p.tree = toHex(*git_commit_tree_id(t.get()));
                    p.message = commitMessage(t.get());
                    p.base = p.message;
                    const Signature a = commitAuthor(t.get());
                    p.author = Person{a->name, a->email, a->when.time, a->when.offset};
                    p.mapSource = false;
                    p.amended = target;
                    p.contributors = std::move(contributors);
                    p.dateFrom = dateFrom;
                    if (droppedHead) // the dropped head's step names the amended commit, whoever asked
                        p.alsoKey = previous;
                    pending = std::move(p);
                    currentKey = key;
                }
                Commit src = m->commit(step.source);
                const std::string srcTree = toHex(*git_commit_tree_id(src.get()));
                const std::string srcBaseCommit = git_commit_parentcount(src.get()) > 0
                    ? toHex(*git_commit_parent_id(src.get(), 0)) : std::string();
                const std::string srcBase = srcBaseCommit.empty() ? m->emptyTree() : m->treeOf(srcBaseCommit);
                // `pending->tree` is a growing squash accumulator, not one commit's tree: no ours label.
                const std::string merged = m->mergeTrees(srcBase, pending->tree, srcTree, key, step.source, plan, result,
                    /*oursCommit=*/{}, srcBaseCommit);
                // Git 2.56 (--empty=drop) drops a fixup/squash that adds nothing, without its message
                // and without a post-rewrite entry. A member that was empty before the rebase stays.
                if (plan.emptied == Emptied::Drop && merged == pending->tree && !originallyEmpty(step.source)) {
                    // The group message sits on the last member: keep it. Git keeps the target as it is.
                    if (step.message && pending->alsoKey.empty())
                        pending->message = *step.message;
                    if (pending->squashed.empty() && !pending->amended.empty()) {
                        pending->unchanged = true;
                        pending->source = pending->amended;
                    }
                    continue;
                }
                pending->tree = merged;
                pending->squashed.push_back(step.source);
                pending->contributors.push_back(step.source);
                pending->unchanged = false;
                if (!pending->amended.empty())
                    pending->source.clear();
                if (!pending->alsoKey.empty()) {
                    // A dropped head: git's message is built from the amended commit's (the base) and the members.
                    pending->members.push_back({commitMessage(src.get()), step.fold});
                    pending->editor = pending->editor || step.fold == Step::Fold::Squash || step.foldEdit;
                    if (pending->editor) // git opens an editor: record its text
                        result.droppedHeadTemplates[pending->alsoKey] = squashTemplate(pending->base, pending->members);
                }
                if (step.message && (step.messageEdited || pending->alsoKey.empty())) {
                    pending->message = *step.message; // the edited group message wins, as in git
                } else if (pending->alsoKey.empty()) {
                    // not a dropped head: the plan carries the message
                } else if (pending->editor) {
                    pending->message = cleanupMessage(result.droppedHeadTemplates.at(pending->alsoKey));
                } else if (step.fold == Step::Fold::UseSource) {
                    pending->message = pending->members.back().first; // fixup -C: verbatim, no cleanup
                }
                continue; // (the group keeps its first commit's author)
            }
            flush();
            currentKey = key;
            Pending p;
            p.key = key;
            p.source = step.kind == Step::Kind::Pick || step.kind == Step::Kind::Merge ? step.source : std::string();
            p.mapSource = step.mapSource;
            p.ownAuthor = step.kind == Step::Kind::Pick && step.revert;
            if (!p.source.empty())
                p.contributors = {p.source};
            p.dateFrom = p.source;
            std::vector<std::string> originalParents;
            if (!step.source.empty()) {
                Commit src = m->commit(step.source);
                for (unsigned i = 0; i < git_commit_parentcount(src.get()); ++i)
                    originalParents.push_back(toHex(*git_commit_parent_id(src.get(), i)));
                p.message = commitMessage(src.get());
            }
            const std::vector<std::string>& parentRefs = step.sourceParents ? originalParents : step.parents;
            for (const auto& r : parentRefs) {
                const std::string id = resolve(r);
                if (!id.empty() && std::find(p.parents.begin(), p.parents.end(), id) == p.parents.end())
                    p.parents.push_back(id);
            }
            if (step.gitMerge && !p.parents.empty()) { // (a head equal to the first parent is gone already)
                // Heads already merged (in the first parent's or another head's history) are left out.
                auto contains = [&](const std::string& tip, const std::string& id) {
                    if (tip == id)
                        return true;
                    const git_oid a = fromHexOrThrow(tip), b = fromHexOrThrow(id);
                    const bool yes = git_graph_descendant_of(m->repo.get(), &a, &b) == 1;
                    git_error_clear();
                    return yes;
                };
                std::vector<std::string> kept{p.parents.front()};
                for (size_t k = 1; k < p.parents.size(); ++k) {
                    bool merged = contains(p.parents.front(), p.parents[k]);
                    for (size_t j = 1; j < p.parents.size() && !merged; ++j)
                        merged = j != k && contains(p.parents[j], p.parents[k]);
                    if (!merged)
                        kept.push_back(p.parents[k]);
                }
                p.parents = std::move(kept);
                if (p.parents.size() == 1) {
                    // Nothing to merge: no commit, HEAD stays.
                    byKey[key] = p.parents.front();
                    result.steps[key] = p.parents.front();
                    if (!step.source.empty() && step.mapSource)
                        newOf[step.source] = p.parents.front(); // branches and HEAD on the merge follow
                    continue;
                }
            }
            if (step.message)
                p.message = *step.message;
            p.author = step.author;
            const std::string newBaseTree = p.parents.empty() ? m->emptyTree() : m->treeOf(p.parents.front());
            // A merge onto the parents it had: the merge as it was (its own resolution included).
            const bool reuseMerge = step.kind == Step::Kind::Merge && step.gitMerge && !step.source.empty()
                && !step.forceNew && !step.message && !step.author && p.parents == originalParents;
            if (reuseMerge) {
                p.tree = m->treeOf(step.source);
            } else if (step.tree) {
                p.tree = *step.tree;
            } else if (step.kind == Step::Kind::Empty) {
                p.tree = newBaseTree;
            } else if (step.kind == Step::Kind::Merge) {
                // Parents merged pairwise onto the first, each against the merge base.
                p.tree = newBaseTree;
                for (size_t k = 1; k < p.parents.size(); ++k) {
                    git_oid a = fromHexOrThrow(p.parents.front()), b = fromHexOrThrow(p.parents[k]), mb;
                    std::string baseTree = m->emptyTree();
                    std::string baseCommit;
                    const int baseRc = git_merge_base(&mb, m->repo.get(), &a, &b);
                    if (baseRc == 0) {
                        baseCommit = toHex(mb);
                        baseTree = m->treeOf(baseCommit);
                    } else if (baseRc != GIT_ENOTFOUND) {
                        check(baseRc, "git_merge_base"); // no common ancestor is normal; other errors are not
                    }
                    git_error_clear();
                    // `p.tree` is the pairwise merge accumulator, not one commit's tree: no ours label.
                    p.tree = m->mergeTrees(baseTree, p.tree, m->treeOf(p.parents[k]), key, p.parents[k], plan, result,
                        /*oursCommit=*/{}, baseCommit);
                }
            } else {
                Commit src = m->commit(step.source);
                const std::string srcTree = toHex(*git_commit_tree_id(src.get()));
                const std::string baseCommit = originalParents.empty() ? std::string() : originalParents.front();
                const std::string oldBaseTree = baseCommit.empty() ? m->emptyTree() : m->treeOf(baseCommit);
                // `ours` is replayed onto the new parent `p.parents.front()` (the engine's step state).
                std::string oursCommit = p.parents.empty() ? std::string() : p.parents.front();
                if (auto o = originalOf.find(oursCommit); o != originalOf.end())
                    oursCommit = o->second;
                if (step.revert) {
                    // The source's tree is the base and its parent's the change (git revert): side B
                    // is the parent's content (or `revertTree`: the source's tree with only part of its
                    // change taken back), labelled by the parent; the base by the source.
                    p.tree = m->mergeTrees(srcTree, newBaseTree, step.revertTree ? *step.revertTree : oldBaseTree, key, baseCommit.empty() ? step.source : baseCommit,
                        plan, result, oursCommit, step.source);
                } else {
                    std::string change = srcTree;
                    if (!step.onlyPaths.empty())
                        change = m->filteredChange(oldBaseTree, srcTree, step.onlyPaths);
                    p.tree = m->mergeTrees(oldBaseTree, newBaseTree, change, key, step.source, plan, result,
                        oursCommit, baseCommit);
                    // A replayed merge keeps its own resolution, and what arrives through each other
                    // rewritten parent is carried in too (the first parent's change came in above).
                    if (step.kind == Step::Kind::Pick && step.onlyPaths.empty() && step.sourceParents) {
                        for (size_t k = 1; k < originalParents.size(); ++k) {
                            const std::string& old = originalParents[k];
                            const std::string neu = resolve(old);
                            if (neu.empty() || neu == old)
                                continue;
                            // `p.tree` is a growing accumulator, not one commit's tree: no ours label.
                            std::string theirs = neu;
                            if (auto o = originalOf.find(neu); o != originalOf.end() && !o->second.empty())
                                theirs = o->second;
                            p.tree = m->mergeTrees(m->treeOf(old), p.tree, m->treeOf(neu), key, theirs, plan, result,
                                /*oursCommit=*/{}, old);
                        }
                    }
                }
            }
            if (!step.setFiles.empty() || !step.setGitlinks.empty()) {
                Tree t = lookupTree(m->repo.get(), fromHexOrThrow(p.tree));
                std::vector<git_tree_update> updates;
                for (const auto& [path, content] : step.setFiles) {
                    git_tree_update u{};
                    u.path = path.c_str();
                    if (!content) {
                        u.action = GIT_TREE_UPDATE_REMOVE;
                    } else {
                        u.action = GIT_TREE_UPDATE_UPSERT;
                        u.id = m->writeBlob(*content);
                        u.filemode = GIT_FILEMODE_BLOB;
                        git_tree_entry* raw = nullptr;
                        if (git_tree_entry_bypath(&raw, t.get(), path.c_str()) == 0) {
                            TreeEntry e(raw);
                            u.filemode = git_tree_entry_filemode(e.get());
                        } else {
                            git_error_clear();
                        }
                    }
                    updates.push_back(u);
                }
                for (const auto& [path, commit] : step.setGitlinks) {
                    git_tree_update u{};
                    u.path = path.c_str();
                    u.action = GIT_TREE_UPDATE_UPSERT;
                    u.id = fromHexOrThrow(commit);
                    u.filemode = GIT_FILEMODE_COMMIT;
                    updates.push_back(u);
                }
                git_oid out;
                check(git_tree_create_updated(&out, m->repo.get(), t.get(), updates.size(), updates.data()), "git_tree_create_updated");
                p.tree = toHex(out);
            }
            p.unchanged = step.kind == Step::Kind::Pick && !step.forceNew && p.parents == originalParents && !step.message
                && !step.author && p.tree == m->treeOf(step.source);
            if (reuseMerge)
                p.unchanged = true;
            if (step.kind != Step::Kind::Pick && !p.message.size() && step.message)
                p.message = *step.message;
            pending = std::move(p);
        }
        flush();
        for (const auto& d : droppedSet)
            if (!newOf.count(d))
            {
                // Children and branches go to the replacement parent. Every commit on the walked
                // run has the same answer: store it, so a long run costs one walk.
                std::vector<std::string> chain;
                const std::string to = resolve(d, &chain);
                newOf[d] = to;
                for (const auto& c : chain)
                    newOf.emplace(c, to);
            }
        for (const auto& [orig, now] : newOf)
            if (orig != now)
                result.mapping[orig] = now;
        result.rewritten = result.mapping;
        for (const auto& [orig, now] : reported)
            result.rewritten[orig] = now;
        for (const auto& src : droppedPicks)
            if (!reported.count(src))
                result.rewritten.erase(src);

        // Ref moves: local branches (never remote-tracking ones) and a detached HEAD.
        const std::map<std::string, std::string> otherWorktreeBranches = branchesInOtherWorktrees(m->repo.get());
        std::string headRef; // this worktree's branch, "" when detached
        {
            headRef = headTarget(m->repo.get());
            git_oid head;
            if (git_reference_name_to_id(&head, m->repo.get(), "HEAD") == 0)
                result.headBefore = toHex(head);
            git_error_clear();
        }
        result.headAfter = result.headBefore;
        if (!plan.keepBranches) {
            forEachReference(m->repo.get(), [&](git_reference* ref) {
                const std::string name = git_reference_name(ref);
                if (name.rfind("refs/heads/", 0) != 0 || git_reference_type(ref) != GIT_REFERENCE_DIRECT)
                    return true;
                const std::string target = toHex(*git_reference_target(ref));
                auto it = result.mapping.find(target);
                if (it == result.mapping.end() || plan.refsToSteps.count(name))
                    return true;
                RefMove mv{name, target, it->second, otherWorktreeBranches.count(name) > 0};
                result.moves.push_back(mv);
                if (name == headRef)
                    result.headAfter = it->second;
                return true;
            });
        }
        // A step key, or "=<id>" for exactly that commit ("" when unknown).
        auto target = [&](const std::string& stepKey) -> std::string {
            if (stepKey.rfind("=", 0) == 0)
                return stepKey.substr(1);
            auto it = byKey.find(stepKey);
            return it == byKey.end() ? std::string() : it->second;
        };
        for (const auto& [ref, stepKey] : plan.refsToSteps) {
            const std::string to = target(stepKey);
            if (to.empty())
                continue;
            git_oid current;
            std::string old;
            if (git_reference_name_to_id(&current, m->repo.get(), ref.c_str()) == 0)
                old = toHex(current);
            git_error_clear();
            if (old == to)
                continue;
            result.moves.push_back(RefMove{ref, old, to, otherWorktreeBranches.count(ref) > 0});
            if (ref == headRef)
                result.headAfter = to;
        }
        bool detachesHead = false; // HEAD becomes detached by this rewrite
        if (!plan.detachHeadAt.empty()) {
            if (const std::string to = target(plan.detachHeadAt); !to.empty() && to != result.headBefore) {
                detachesHead = true;
                // HEAD becomes detached: its symbolic value is replaced (see apply).
                result.moves.push_back(RefMove{"HEAD", result.headBefore, to, false});
                result.headAfter = to;
            }
        } else if (headRef.empty() && !plan.keepHead && !result.headBefore.empty()) {
            if (auto it = result.mapping.find(result.headBefore); it != result.mapping.end()) {
                result.moves.push_back(RefMove{"HEAD", result.headBefore, it->second, false});
                result.headAfter = it->second;
            }
        }

        // Keep refs (libgg/Keep.hpp) follow the commits they keep the way local branches do: the ref of a
        // rewritten (or dropped) commit goes, and what replaced the commit is kept instead.
        if (!plan.keepBranches)
            for (const auto& kept : keep::read(m->repo.get())) {
                const auto it = result.mapping.find(kept);
                if (it == result.mapping.end() || it->second.empty())
                    continue;
                result.keepDeleted.push_back(kept);
                result.keepExtra.push_back(it->second);
            }
        // A commit the rewrite put a detached HEAD on is kept too (a duplicate, an insert, a rewritten tip).
        if ((headRef.empty() || detachesHead) && !result.headAfter.empty() && result.headAfter != result.headBefore
            && std::find(result.keepExtra.begin(), result.keepExtra.end(), result.headAfter) == result.keepExtra.end())
            result.keepExtra.push_back(result.headAfter);

        // Commits that gain or lose first-class conflicts, compared with every original commit
        // they hold (a squashed conflicted commit carries its conflicts along, it adds none).
        for (const auto& [now, sources] : contributorsOf) {
            std::set<std::pair<std::string, int>> before;
            std::set<std::string> beforePaths;
            for (const auto& src : sources)
                for (const auto& f : gg::conflicts::commitConflicts(m->repo.get(), fromHexOrThrow(src), m->conflictCache)) {
                    before.emplace(f.path, f.sides);
                    beforePaths.insert(f.path);
                }
            std::set<std::string> afterPaths;
            bool gained = false;
            for (const auto& f : gg::conflicts::commitConflicts(m->repo.get(), fromHexOrThrow(now), m->conflictCache)) {
                afterPaths.insert(f.path);
                gained = gained || !before.count({f.path, f.sides});
            }
            if (gained)
                result.conflicted.push_back(now);
            if (std::any_of(beforePaths.begin(), beforePaths.end(), [&](const std::string& p) { return !afterPaths.count(p); }))
                result.resolved.push_back(now);
        }
        // A commit on any remote ref asks first (GG-43).
        std::vector<git_oid> remoteTips;
        forEachReference(m->repo.get(), [&](git_reference* ref) {
            if (std::string(git_reference_name(ref)).rfind("refs/remotes/", 0) == 0 && git_reference_type(ref) == GIT_REFERENCE_DIRECT)
                remoteTips.push_back(*git_reference_target(ref));
            return true;
        });
        if (!remoteTips.empty()) {
            // One walk: the commits no remote tip reaches are local. All others are published.
            git_revwalk* raw = nullptr;
            check(git_revwalk_new(&raw, m->repo.get()), "git_revwalk_new");
            Revwalk walk(raw);
            for (const auto& [orig, now] : result.mapping) {
                const git_oid o = fromHexOrThrow(orig);
                check(git_revwalk_push(walk.get(), &o), "git_revwalk_push");
            }
            for (const auto& tip : remoteTips)
                git_revwalk_hide(walk.get(), &tip);
            git_error_clear();
            std::set<std::string> local;
            git_oid id;
            while (git_revwalk_next(&id, walk.get()) == 0)
                local.insert(toHex(id));
            git_error_clear();
            for (const auto& [orig, now] : result.mapping)
                if (!local.count(orig))
                    result.published.push_back(orig);
        }
        result.ok = result.unresolved.empty();
        if (!result.ok)
            result.error = std::to_string(result.unresolved.size()) + " conflict(s) need a decision";
    } catch (const std::exception& e) {
        result.ok = false;
        result.error = e.what();
    }
    return result;
}

bool Rewriter::apply(const Plan& plan, Result& result, std::string& error, const gg::CancelToken& cancel)
{
    assertNotUiThread("Rewriter::apply");
    if (!result.ok) {
        error = result.error.empty() ? "the rewrite is not complete" : result.error;
        return false;
    }
    if (!result.changed())
        return true;
    // Until the refs change a cancel leaves everything as it was. Only the pre-rebase hook is
    // killed by a cancel: update-index and read-tree take index.lock, and a hard kill (Windows)
    // would leave it stale, so they only check the token before they start. The steps after the
    // ref update never check it (they would leave refs and index apart).
    auto cancellableGit = [&](std::vector<std::string> args) {
        throwIfCancelled(cancel);
        RunRequest request;
        request.args.emplace_back("git");
        for (auto& a : args)
            request.args.push_back(std::move(a));
        request.cwd = m->cwd;
        request.cancel = cancel;
        RunResult r = run(request);
        if (r.cancelled)
            throw gg::Cancelled{};
        return r;
    };
    // 1. pre-rebase may veto a rebase-like rewrite (before anything is written).
    if (plan.rebaseLike && !m->bare) {
        std::vector<std::string> args{"hook", "run", "--ignore-missing", "pre-rebase", "--", plan.upstream};
        const RunResult r = cancellableGit(args);
        if (!r.ok()) {
            error = "the pre-rebase hook refused the rewrite: " + r.message();
            return false;
        }
    }
    // 2. Objects: the in-memory store becomes one pack.
    try {
        // Only the objects in the store: git_mempack_dump() packs the whole tree of every new
        // commit (all objects reachable from it), although the store only holds what the
        // rewrite created (a write of an object that exists already is skipped by the odb).
        size_t count = 0;
        check(git_mempack_object_count(&count, m->mempack), "git_mempack_object_count");
        git_buf pack = GIT_BUF_INIT;
        std::unique_ptr<git_buf, decltype(&git_buf_dispose)> packOwner(&pack, &git_buf_dispose);
        if (count > 0) {
            git_packbuilder* rawBuilder = nullptr;
            check(git_packbuilder_new(&rawBuilder, m->repo.get()), "git_packbuilder_new");
            std::unique_ptr<git_packbuilder, decltype(&git_packbuilder_free)> builder(rawBuilder, &git_packbuilder_free);
            git_packbuilder_set_threads(builder.get(), 0);
            check(git_mempack_write_thin_pack(m->mempack, builder.get()), "git_mempack_write_thin_pack");
            check(git_packbuilder_write_buf(&pack, builder.get()), "git_packbuilder_write_buf");
        }
        if (pack.size > 0) {
            git_odb* rawOdb = nullptr;
            check(git_repository_odb(&rawOdb, m->repo.get()), "git_repository_odb");
            Odb odb(rawOdb);
            git_odb_writepack* wp = nullptr;
            check(git_odb_write_pack(&wp, odb.get(), nullptr, nullptr), "git_odb_write_pack");
            git_indexer_progress stats{};
            const int a = wp->append(wp, pack.ptr, pack.size, &stats);
            const int c = a == 0 ? wp->commit(wp, &stats) : a;
            wp->free(wp);
            check(c, "writing the rewritten objects");
        }
        if (signsCommits(m->repo.get())) {
            m->signCreated(result, cancel);
        } else {
            const std::set<std::string> fresh(m->created.begin(), m->created.end());
            for (const auto& [original, now] : result.mapping) {
                if (!fresh.count(now))
                    continue; // dropped: its place went to a commit that exists
                git_buf signature = GIT_BUF_INIT;
                if (git_commit_header_field(&signature, m->commit(original).get(), "gpgsig") == 0)
                    ++result.lostSignatures;
                git_buf_dispose(&signature);
            }
            git_error_clear();
        }
    } catch (const gg::Cancelled&) {
        throw;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    // 3. Working tree: check first that it can follow (local changes may be in the way).
    const bool headMoved = !m->bare && !result.headBefore.empty() && result.headAfter != result.headBefore;
    const bool moveWorktree = headMoved && !plan.keepWorktree;
    std::string oldTree, newTree;
    if (moveWorktree) {
        throwIfCancelled(cancel);
        git(m->cwd, {"update-index", "-q", "--refresh"}); // stat data, so unchanged files count as unchanged
        oldTree = result.headBefore + "^{tree}";
        newTree = result.headAfter + "^{tree}";
        throwIfCancelled(cancel);
        const RunResult dry = git(m->cwd, {"read-tree", "-m", "-u", "-n", oldTree, newTree});
        if (!dry.ok()) {
            error = "local changes would be overwritten: " + dry.message();
            return false;
        }
    }
    // 4. Every ref in one transaction.
    auto transaction = [&](bool forward) {
        std::string input = "option no-deref\n";
        for (const auto& mv : result.moves) {
            const std::string from = forward ? mv.oldId : mv.newId;
            const std::string to = forward ? mv.newId : mv.oldId;
            if (to.empty())
                input += "delete " + mv.ref + " " + from + "\n";
            else if (from.empty())
                input += "create " + mv.ref + " " + to + "\n";
            else
                input += "update " + mv.ref + " " + to + " " + from + "\n";
        }
        for (const auto& kept : result.keepDeleted)
            input += std::string(forward ? "delete " : "create ") + keep::refName(kept) + " " + kept + "\n";
        return git(m->cwd, {"update-ref", "--create-reflog", "-m", plan.reflogMessage, "--stdin"}, input);
    };
    throwIfCancelled(cancel); // the last point to stop: the next step changes the refs
    const RunResult refs = transaction(true);
    if (!refs.ok()) {
        error = refs.message();
        return false;
    }
    // 5. The working tree follows HEAD (or only the index does). A failure puts the refs back.
    auto failAndRollback = [&](const RunResult& failed) {
        const RunResult back = transaction(false);
        error = failed.message();
        if (!back.ok())
            error += "; refs not restored: " + back.message();
        return false;
    };
    if (headMoved && plan.keepWorktree) {
        // Only the paths that HEAD changes get a new index entry, so other staged files stay staged.
        // The raw record is ":<mode> <mode> <id> <id> <status>\0<path>\0"; mode 0 removes the path.
        RunResult r = git(m->cwd, {"diff-tree", "-r", "-z", "--no-renames", "--ignore-submodules=none", result.headBefore, result.headAfter});
        if (!r.ok())
            return failAndRollback(r);
        std::string entries;
        for (size_t at = 0; at < r.out.size();) {
            const size_t meta = r.out.find('\0', at);
            const size_t end = r.out.find('\0', meta + 1);
            std::istringstream fields(r.out.substr(at, meta - at));
            std::string oldMode, mode, oldId, id;
            fields >> oldMode >> mode >> oldId >> id;
            entries += mode + " " + id + "\t" + r.out.substr(meta + 1, end - meta); // with the NUL
            at = end + 1;
        }
        r = git(m->cwd, {"update-index", "-z", "--index-info"}, entries);
        if (!r.ok())
            return failAndRollback(r);
        git(m->cwd, {"update-index", "-q", "--refresh"});
    }
    if (moveWorktree) {
        const RunResult r = git(m->cwd, {"read-tree", "-m", "-u", oldTree, newTree});
        if (!r.ok())
            return failAndRollback(r);
    }
    // 6. Hooks git would have run, and the mapping in the journal.
    std::vector<std::pair<std::string, std::string>> rewrites;
    for (const auto& [orig, now] : result.rewritten)
        rewrites.emplace_back(orig, now);
    if (!rewrites.empty() && !m->bare) {
        std::string map;
        for (const auto& [a, b] : rewrites)
            map += a + " " + b + "\n";
        if (gitVersion(m->cwd) >= 240) {
            const fs::path mapFile = fs::path(git_repository_commondir(m->repo.get())) / "gg" / ("rewrite-" + journal::Journal::newOperationId());
            std::error_code ec;
            if (makeDirsUnder(mapFile.parent_path().parent_path(), mapFile.parent_path(), ec)) {
                std::ofstream f(mapFile, std::ios::binary);
                f << map;
            }
            git(m->cwd, {"hook", "run", "--ignore-missing", "--to-stdin=" + mapFile.string(), "post-rewrite", "--", plan.rewriteKind});
            fs::remove(mapFile, ec);
        } else {
            // git before 2.40 has no `git hook run --to-stdin`. Run the hook the way its
            // sequencer does (core.hooksPath or $GIT_DIR/hooks, only when executable, the list on
            // stdin), through a `!` alias so git's own shell runs it on every platform.
            git(m->cwd,
                {"-c",
                    "alias.gg-post-rewrite=!f() { h=$(git rev-parse --git-path hooks/post-rewrite) && "
                    "if test -x \"$h\"; then \"$h\" \"$@\"; fi; }; f",
                    "gg-post-rewrite", plan.rewriteKind},
                map);
        }
    }
    if (moveWorktree)
        git(m->cwd, {"hook", "run", "--ignore-missing", "post-checkout", "--", result.headBefore, result.headAfter, "1"});
    if (const std::string op = currentOperation(); !op.empty() && !rewrites.empty()) {
        journal::Journal j{fs::path(git_repository_commondir(m->repo.get()))};
        j.appendRewrites(op, rewrites);
    }
    return true;
}

std::vector<std::string> descendants(git_repository* repo, const std::vector<std::string>& changed)
{
    assertNotUiThread("rewrite::descendants");
    std::set<std::string> affected(changed.begin(), changed.end());
    git_revwalk* raw = nullptr;
    check(git_revwalk_new(&raw, repo), "git_revwalk_new");
    Revwalk walk(raw);
    git_revwalk_sorting(walk.get(), GIT_SORT_TOPOLOGICAL | GIT_SORT_REVERSE);
    forEachReference(repo, [&](git_reference* ref) {
        if (std::string(git_reference_name(ref)).rfind("refs/heads/", 0) == 0 && git_reference_type(ref) == GIT_REFERENCE_DIRECT)
            git_revwalk_push(walk.get(), git_reference_target(ref));
        return true;
    });
    git_oid head;
    if (git_reference_name_to_id(&head, repo, "HEAD") == 0) // (not when unborn)
        git_revwalk_push(walk.get(), &head);
    for (const auto& kept : keep::read(repo)) // kept commits are rewritten along with the rest
        if (const auto id = fromHex(kept))
            git_revwalk_push(walk.get(), &*id);
    std::vector<git_oid> ids;
    for (const auto& c : changed) {
        Commit commit = lookupCommit(repo, fromHexOrThrow(c));
        ids.push_back(*git_commit_id(commit.get()));
        git_revwalk_push(walk.get(), &ids.back()); // included even when unreachable
    }
    // Hide only below the common base: a parent between two changed commits must stay in the walk.
    git_oid base{};
    bool hasBase = ids.size() == 1;
    if (hasBase)
        base = ids[0];
    else if (ids.size() > 1)
        hasBase = git_merge_base_octopus(&base, repo, ids.size(), ids.data()) == 0;
    if (hasBase) {
        Commit b = lookupCommit(repo, base);
        for (unsigned i = 0; i < git_commit_parentcount(b.get()); ++i)
            git_revwalk_hide(walk.get(), git_commit_parent_id(b.get(), i));
    }
    git_error_clear();
    std::vector<std::string> out;
    git_oid id;
    while (git_revwalk_next(&id, walk.get()) == 0) {
        const std::string hex = toHex(id);
        bool isAffected = affected.count(hex) > 0;
        if (!isAffected) {
            Commit c = lookupCommit(repo, id);
            for (unsigned i = 0; i < git_commit_parentcount(c.get()) && !isAffected; ++i)
                isAffected = affected.count(toHex(*git_commit_parent_id(c.get(), i))) > 0;
        }
        if (isAffected) {
            affected.insert(hex);
            out.push_back(hex);
        }
    }
    git_error_clear();
    return out;
}

std::vector<std::string> rangeToMove(git_repository* repo, const std::string& tip, const std::string& dest)
{
    assertNotUiThread("rewrite::rangeToMove");
    const git_oid tipId = *git_commit_id(lookupCommit(repo, fromHexOrThrow(tip)).get()); // (fails on a bad id)
    const git_oid destId = *git_commit_id(lookupCommit(repo, fromHexOrThrow(dest)).get());
    git_revwalk* raw = nullptr;
    check(git_revwalk_new(&raw, repo), "git_revwalk_new");
    Revwalk walk(raw);
    git_revwalk_sorting(walk.get(), GIT_SORT_TOPOLOGICAL | GIT_SORT_REVERSE);
    git_revwalk_push(walk.get(), &tipId);
    git_revwalk_hide(walk.get(), &destId);
    git_error_clear();
    std::vector<std::string> out;
    git_oid id;
    while (git_revwalk_next(&id, walk.get()) == 0)
        out.push_back(toHex(id));
    git_error_clear();
    return out;
}

Plan replayPlan(git_repository* repo, const std::vector<std::string>& changed)
{
    Plan plan;
    for (const auto& c : descendants(repo, changed)) {
        Step s;
        s.source = c;
        plan.steps.push_back(std::move(s));
    }
    return plan;
}

std::optional<HeadPath> headPathPlan(git_repository* repo, const Plan& plan)
{
    assertNotUiThread("rewrite::headPathPlan");
    if (plan.keepBranches || plan.keepHead)
        return std::nullopt;
    std::set<std::string> inPlan(plan.dropped.begin(), plan.dropped.end());
    for (const auto& step : plan.steps)
        if (!step.source.empty())
            inPlan.insert(step.source);
    git_oid head;
    if (git_reference_name_to_id(&head, repo, "HEAD") != 0) { // (unborn)
        git_error_clear();
        return std::nullopt;
    }
    if (!inPlan.count(toHex(head)))
        return std::nullopt;
    std::set<std::string> onPath;
    std::vector<std::string> stack{toHex(head)};
    while (!stack.empty()) {
        const std::string id = stack.back();
        stack.pop_back();
        if (!inPlan.count(id) || !onPath.insert(id).second)
            continue;
        const auto oid = fromHex(id);
        if (!oid)
            continue;
        git_commit* raw = nullptr;
        if (git_commit_lookup(&raw, repo, &*oid) != 0)
            continue;
        Commit commit(raw);
        for (unsigned i = 0; i < git_commit_parentcount(commit.get()); ++i)
            stack.push_back(toHex(*git_commit_parent_id(commit.get(), i)));
    }
    git_error_clear();
    HeadPath out;
    out.plan = plan;
    out.plan.steps.clear();
    std::set<std::string> removed;
    bool previousRemoved = false;
    for (const auto& step : plan.steps) {
        if (step.source.empty() || onPath.count(step.source)) {
            // A squash step folds into the step before it: that step must stay.
            if (step.kind == Step::Kind::Squash && previousRemoved)
                return std::nullopt;
            previousRemoved = false;
            out.plan.steps.push_back(step);
            continue;
        }
        previousRemoved = true;
        Step plain;
        plain.source = step.source;
        if (!(step == plain))
            return std::nullopt;
        removed.insert(step.source);
        ++out.leftOut;
    }
    if (removed.empty())
        return std::nullopt;
    for (const auto& d : plan.dropped)
        if (!onPath.count(d))
            return std::nullopt;
    const auto isRemoved = [&](const std::string& name) {
        return removed.count(name) != 0 || (!name.empty() && name[0] == '=' && removed.count(name.substr(1)) != 0);
    };
    for (const auto& step : out.plan.steps) {
        if (isRemoved(step.key))
            return std::nullopt;
        for (const auto& parent : step.parents)
            if (isRemoved(parent))
                return std::nullopt;
    }
    for (const auto& [ref, target] : plan.refsToSteps)
        if (isRemoved(target))
            return std::nullopt;
    for (const auto& [from, to] : plan.parentRedirect)
        if (isRemoved(from) || isRemoved(to))
            return std::nullopt;
    if (isRemoved(plan.detachHeadAt))
        return std::nullopt;
    forEachReference(repo, [&](git_reference* ref) {
        if (std::string(git_reference_name(ref)).rfind("refs/heads/", 0) == 0 && git_reference_type(ref) == GIT_REFERENCE_DIRECT
            && removed.count(toHex(*git_reference_target(ref))))
            out.branches.push_back(git_reference_name(ref));
        return true;
    });
    git_error_clear();
    return out;
}

Plan insertPlan(git_repository* repo, const std::string& at, bool before, const std::string& message)
{
    std::string msg = message;
    if (!msg.empty() && msg.back() != '\n')
        msg.push_back('\n');
    Commit atCommit = lookupCommit(repo, fromHexOrThrow(at));
    std::vector<std::string> atParents;
    for (unsigned i = 0; i < git_commit_parentcount(atCommit.get()); ++i)
        atParents.push_back(toHex(*git_commit_parent_id(atCommit.get(), i)));
    Step inserted;
    inserted.kind = Step::Kind::Empty;
    inserted.key = "inserted";
    inserted.sourceParents = false;
    inserted.forceNew = true;
    inserted.message = msg;
    Plan plan;
    if (before) {
        for (const auto& p : atParents)
            inserted.parents.push_back("=" + p);
        plan = replayPlan(repo, {at});
        plan.steps.insert(plan.steps.begin(), inserted);
        for (auto& st : plan.steps)
            if (st.source == at) {
                st.sourceParents = false;
                st.parents = {"inserted"};
                for (size_t k = 1; k < atParents.size(); ++k)
                    st.parents.push_back(atParents[k]);
            }
        plan.reflogMessage = "new commit before " + at.substr(0, 10);
        return plan;
    }
    inserted.parents = {"=" + at};
    for (const auto& c : descendants(repo, {at})) {
        if (c == at)
            continue;
        Step st;
        st.source = c;
        plan.steps.push_back(std::move(st));
    }
    plan.steps.insert(plan.steps.begin(), inserted);
    plan.parentRedirect[at] = "inserted";
    plan.reflogMessage = "new commit after " + at.substr(0, 10);
    if (plan.steps.size() == 1) {
        // Nothing after it: the branches (and a detached HEAD) at the commit advance.
        forEachReference(repo, [&](git_reference* ref) {
            const std::string name = git_reference_name(ref);
            if (name.rfind("refs/heads/", 0) == 0 && git_reference_type(ref) == GIT_REFERENCE_DIRECT
                && toHex(*git_reference_target(ref)) == at)
                plan.refsToSteps[name] = "inserted";
            return true;
        });
        git_oid head;
        if (git_repository_head_detached(repo) == 1 && git_reference_name_to_id(&head, repo, "HEAD") == 0 && toHex(head) == at)
            plan.detachHeadAt = "inserted";
        git_error_clear();
    }
    return plan;
}

std::string applyPatchToTree(git_repository* repo, const std::string& tree, const std::string& patch)
{
    git_diff* rawDiff = nullptr;
    git_diff_parse_options parse = GIT_DIFF_PARSE_OPTIONS_INIT;
    parse.oid_type = oidType(repo);
    check(git_diff_from_buffer(&rawDiff, patch.data(), patch.size(), &parse), "git_diff_from_buffer");
    Diff diff(rawDiff);
    Tree base = lookupTree(repo, fromHexOrThrow(tree));
    git_index* rawIndex = nullptr;
    git_apply_options opts = GIT_APPLY_OPTIONS_INIT;
    check(git_apply_to_tree(&rawIndex, repo, base.get(), diff.get(), &opts), "git_apply_to_tree");
    Index index(rawIndex);
    // A patch without mode lines keeps the file's mode (libgit2 would write 100644).
    for (size_t i = 0; i < git_diff_num_deltas(diff.get()); ++i) {
        const git_diff_delta* d = git_diff_get_delta(diff.get(), i);
        if (d->status != GIT_DELTA_MODIFIED)
            continue; // added or deleted: the patch has the mode
        git_tree_entry* rawEntry = nullptr; // applied, so it is there
        check(git_tree_entry_bypath(&rawEntry, base.get(), d->old_file.path), "git_tree_entry_bypath");
        TreeEntry entry(rawEntry);
        const git_index_entry* now = git_index_get_bypath(index.get(), d->new_file.path, 0);
        git_index_entry kept = *now;
        kept.mode = git_tree_entry_filemode(entry.get());
        check(git_index_add(index.get(), &kept), "git_index_add");
    }
    git_oid out;
    check(git_index_write_tree_to(&out, index.get(), repo), "git_index_write_tree_to");
    return toHex(out);
}

namespace {
// The path of a "--- "/"+++ " line value, as written (C-quoted or plain), without the "a/" or "b/" prefix.
std::string pathOfHeader(std::string token)
{
    if (!token.empty() && token.back() == '\t')
        token.pop_back(); // git ends a name with a space by a tab
    if (token.size() > 1 && token[0] == '"')
        return token.substr(3, token.size() - 4);
    return token.substr(2);
}
// The same token with the side prefix "a" or "b" and the quoting of the path.
std::string withSide(const std::string& body, bool quoted, const char* side)
{
    return quoted ? "\"" + std::string(side) + "/" + body + "\"" : std::string(side) + "/" + body;
}
} // namespace

std::string contentPatch(const std::string& patch, bool atOld)
{
    // The header lines run to the first hunk. A patch without a hunk has no lines to select.
    std::vector<std::string> head;
    size_t pos = 0;
    for (;;) {
        if (pos >= patch.size())
            throw std::runtime_error("the patch has no text hunk (mode change, binary file or empty file)");
        if (patch.compare(pos, 3, "@@ ") == 0)
            break;
        size_t end = patch.find('\n', pos);
        if (end == std::string::npos)
            end = patch.size();
        head.push_back(patch.substr(pos, end - pos));
        pos = end + 1;
    }
    // The path comes from the "---"/"+++" lines: "diff --git a/x b/y" cannot be split safely.
    std::string minus, plus;
    for (const auto& line : head) {
        if (line.rfind("--- ", 0) == 0)
            minus = line.substr(4);
        else if (line.rfind("+++ ", 0) == 0)
            plus = line.substr(4);
    }
    const std::string& first = atOld ? minus : plus;
    const std::string& token = (first.empty() || first == "/dev/null") ? (atOld ? plus : minus) : first;
    if (token.empty() || token == "/dev/null")
        throw std::runtime_error("the patch names no file");
    const std::string path = pathOfHeader(token);
    const bool quoted = token[0] == '"';
    const std::string a = withSide(path, quoted, "a"), b = withSide(path, quoted, "b");
    std::string out = "diff --git " + a + " " + b + "\n";
    for (size_t i = 1; i < head.size(); ++i) {
        const std::string& line = head[i];
        if (line.rfind("new file mode ", 0) == 0 || line.rfind("deleted file mode ", 0) == 0)
            out += line + "\n";
        else if (line.rfind("--- ", 0) == 0)
            out += "--- " + (line == "--- /dev/null" ? std::string("/dev/null") : a) + "\n";
        else if (line.rfind("+++ ", 0) == 0)
            out += "+++ " + (line == "+++ /dev/null" ? std::string("/dev/null") : b) + "\n";
        // "old mode"/"new mode", "rename from"/"rename to": not part of the lines
    }
    return out + patch.substr(pos);
}

std::string reversePatch(const std::string& patch)
{
    std::istringstream in(patch);
    std::string out, line;
    std::string minus;    // the "--- " line until its "+++ " partner
    bool inHunks = false; // after the first "@@": body lines only (a removed "-- x" line is not a header)
    while (std::getline(in, line)) {
        const bool cr = !line.empty() && line.back() == '\r'; // an empty hunk line is a context line
        if (cr)
            line.pop_back();
        auto emit = [&](const std::string& text) { out += text + (cr ? "\r\n" : "\n"); };
        if (line.rfind("@@ ", 0) == 0) {
            // @@ -a,b +c,d @@
            inHunks = true;
            const auto plusPos = line.find(" +", 3);
            const auto end = line.find(" @@", plusPos + 2);
            emit("@@ -" + line.substr(plusPos + 2, end - plusPos - 2) + " +" + line.substr(4, plusPos - 4) + line.substr(end));
        } else if (inHunks) {
            if (line[0] == '+')
                line[0] = '-';
            else if (line[0] == '-')
                line[0] = '+';
            emit(line);
        } else if (line.rfind("--- ", 0) == 0) {
            minus = line.substr(4);
        } else if (line.rfind("+++ ", 0) == 0) {
            // Both name the same path (contentPatch); "/dev/null" changes sides.
            const std::string plus = line.substr(4);
            auto side = [](const std::string& t, const char* s) {
                return t == "/dev/null" ? t : withSide(pathOfHeader(t), t[0] == '"', s);
            };
            emit("--- " + side(plus, "a"));
            emit("+++ " + side(minus, "b"));
        } else if (line.rfind("new file mode ", 0) == 0) {
            emit("deleted file mode " + line.substr(14));
        } else if (line.rfind("deleted file mode ", 0) == 0) {
            emit("new file mode " + line.substr(18));
        } else {
            emit(line); // diff --git a/<path> b/<path>
        }
    }
    return out;
}

} // namespace gg::rewrite
