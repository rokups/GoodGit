#include "util/PatchBuilder.hpp"

#include "util/Ui.hpp"

#include <cstdio>

namespace ggui {

namespace {

std::string header(const core::DiffFile& f, bool partial, bool reverse)
{
    const bool partialReverse = partial && reverse, partialForward = partial && !reverse;
    // (A diff sets both paths, the same unless renamed; a side that does not exist has mode 0.)
    // Selected lines say nothing about the name or the mode of the file: a reverse patch keeps the new ones.
    const std::string& oldPath = reverse && f.oldMode != 0 && f.newMode != 0 ? f.newPath : f.oldPath;
    const std::string& newPath = f.newPath;
    // A partial reverse of a new file (or a partial forward of a deletion) is a plain modification.
    const bool added = f.oldMode == 0 && !partialReverse;
    const bool deleted = f.newMode == 0 && !partialForward;
    std::string h = "diff --git a/" + oldPath + " b/" + newPath + "\n";
    if (added)
        h += "new file mode " + modeText(f.newMode) + "\n";
    else if (deleted)
        h += "deleted file mode " + modeText(f.oldMode) + "\n";
    else if (!partial && !reverse && f.oldMode != f.newMode && f.oldMode != 0 && f.newMode != 0)
        h += "old mode " + modeText(f.oldMode) + "\nnew mode " + modeText(f.newMode) + "\n";
    if (oldPath != newPath && !added && !deleted)
        h += "rename from " + oldPath + "\nrename to " + newPath + "\n";
    h += (added ? std::string("--- /dev/null") : "--- a/" + oldPath) + "\n";
    h += (deleted ? std::string("+++ /dev/null") : "+++ b/" + newPath) + "\n";
    return h;
}

} // namespace

LineSet hunkLines(const core::DiffFile& file, int h)
{
    LineSet s;
    const auto& lines = file.hunks[static_cast<size_t>(h)].lines;
    for (size_t l = 0; l < lines.size(); ++l)
        if (lines[l].origin == '+' || lines[l].origin == '-')
            s.emplace(h, static_cast<int>(l));
    return s;
}

std::string buildPatch(const core::DiffFile& file, LineSet selected, bool reverse)
{
    if (file.linesCut)
        return {}; // a cut line is not the real text: a patch with it would corrupt a file
    // An old last line without a newline that is also in the new text ("b" -> "b\n"): the pair of '-' and '+' is
    // one change. Alone, one of them would drop or repeat the line.
    for (size_t h = 0; h < file.hunks.size(); ++h) {
        const auto& lines = file.hunks[h].lines;
        for (size_t l = 0; l < lines.size(); ++l) {
            if (lines[l].origin != '-' || !lines[l].noNewline)
                continue;
            const auto added = selected.lower_bound({static_cast<int>(h), static_cast<int>(l) + 1});
            const bool addsAfter = added != selected.end() && added->first == static_cast<int>(h);
            for (size_t k = l + 1; k < lines.size(); ++k) {
                if (lines[k].text != lines[l].text || lines[k].noNewline)
                    continue;
                const std::pair<int, int> removed(static_cast<int>(h), static_cast<int>(l)), again(static_cast<int>(h), static_cast<int>(k));
                if (selected.count(removed) || selected.count(again) || (addsAfter && !reverse))
                    selected.insert({removed, again});
                break;
            }
        }
    }
    size_t changed = 0;
    for (size_t h = 0; h < file.hunks.size(); ++h)
        changed += hunkLines(file, static_cast<int>(h)).size();
    size_t chosen = 0;
    for (const auto& [h, l] : selected) {
        const auto& lines = file.hunks[static_cast<size_t>(h)].lines;
        if (lines[static_cast<size_t>(l)].origin != ' ') // (selections are lines of the file)
            ++chosen;
    }
    const bool partial = chosen < changed;
    std::string body;
    long delta = 0;
    bool any = false;
    for (size_t h = 0; h < file.hunks.size(); ++h) {
        const auto& hunk = file.hunks[h];
        std::string text;
        int oldCount = 0, newCount = 0;
        bool changes = false;
        for (size_t l = 0; l < hunk.lines.size(); ++l) {
            const auto& line = hunk.lines[l];
            const bool sel = selected.count({static_cast<int>(h), static_cast<int>(l)}) != 0;
            char origin = line.origin;
            if (origin == '-' && !sel)
                origin = reverse ? 0 : ' ';
            else if (origin == '+' && !sel)
                origin = reverse ? ' ' : 0;
            if (origin == 0)
                continue;
            // The old last line has no newline. When more lines follow it in the result, it needs one.
            bool needsNewline = false;
            if (line.origin == '-' && line.noNewline && sel == reverse)
                for (size_t k = l + 1; k < hunk.lines.size(); ++k)
                    needsNewline = needsNewline || (selected.count({static_cast<int>(h), static_cast<int>(k)}) != 0) != reverse;
            const char* eol = line.crlf || (needsNewline && l > 0 && hunk.lines[l - 1].crlf) ? "\r\n" : "\n";
            if (needsNewline && !reverse) {
                text += '-' + line.text + "\n\\ No newline at end of file\n";
                ++oldCount;
                origin = '+';
            }
            if (origin != ' ')
                changes = true;
            if (origin != '+')
                ++oldCount;
            if (origin != '-')
                ++newCount;
            text.push_back(origin);
            text += line.text;
            text += eol;
            if (line.noNewline && !needsNewline)
                text += "\\ No newline at end of file\n";
        }
        if (!changes)
            continue;
        any = true;
        int oldStart = hunk.oldStart;
        int newStart = hunk.newStart;
        if (!reverse) {
            newStart = static_cast<int>(oldStart + delta + (oldCount == 0 ? 1 : 0) - (newCount == 0 ? 1 : 0));
            if (oldCount == 0 && newCount == 0)
                newStart = oldStart;
            delta += newCount - oldCount;
        } else {
            oldStart = static_cast<int>(newStart + delta + (newCount == 0 ? 1 : 0) - (oldCount == 0 ? 1 : 0));
            delta += oldCount - newCount;
        }
        char hdr[96];
        std::snprintf(hdr, sizeof(hdr), "@@ -%d,%d +%d,%d @@\n", oldStart, oldCount, newStart, newCount);
        body += hdr;
        body += text;
    }
    return any ? header(file, partial, reverse) + body : std::string();
}

} // namespace ggui
