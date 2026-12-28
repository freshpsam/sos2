#include "config.h"
#include "files.h"
#include "panel.h"
#include "browser/network/downloads.h"
#include <WebCore/FileChooser.h>
#include <WebCore/FontCascade.h>
#include <WebCore/GraphicsContextSkia.h>
#include <WebCore/MIMETypeRegistry.h>
#include <WebCore/StringTruncator.h>
#include <wtf/FileSystem.h>
#include <wtf/MainThread.h>
#include <wtf/text/MakeString.h>
#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>

namespace SOS2 {
using namespace WebCore;
using namespace Panel;

namespace {
// One entry in the file picker.
struct FolderEntry {
    String name;
    bool folder = false;
    uint64_t size = 0;
};

// Keep the size column narrow enough for phone displays.
String sizeText(uint64_t size) {
    if (size < 10000) return String::number(size);
    if (size < 10 << 20) return makeString((size + 1023) >> 10, " KiB"_s);
    return makeString(size >> 20, " MiB"_s);
}

// A file control's chooser (openFileChooser): the folder's path along the
// top, its rows below, and for several files or a folder the Choose button
// along the bottom.
class FileChooserPanel final : public PanelView {
public:
    void open(FileChooser &chooser, Document *document) {
        // Another control's while one is open: that one's is cancelled.
        cancel();
        m_chooser = &chooser;
        auto &settings = chooser.settings();
        m_chosen.clear();
        if (several()) {
            for (auto &file : settings.selectedFiles)
                if (inAllowedRoot(file)) m_chosen.append(file);
        }
        becomeOpen(document);
        // Where the files it holds are, else where the last chooser was.
        auto start = settings.selectedFiles.isEmpty()
                         ? m_lastFolder
                         : FileSystem::parentPath(settings.selectedFiles[0]);
        show(start);
    }

    void draw(SkCanvas &canvas, int width, int height) final {
        drawFrame(canvas, width, height, m_list.pressed() == closeTarget);
        auto &font = listFont();
        auto list = area(width, height);
        float available = list.width() - 2 * textInset;
        m_list.draw(canvas, list,
                    [&](GraphicsContext &context, const SkIRect &row, int index, bool pressed) {
                        auto &entry = m_entries[index];
                        float y = baseline(row), sizeWidth = 0;
                        if (!entry.folder) {
                            auto size = sizeText(entry.size);
                            sizeWidth = font.width(size);
                            drawText(context, size, row.right() - textInset - sizeWidth, y,
                                     pressed ? barFace : labelMark);
                            sizeWidth += textInset;
                        }
                        // A folder's name ends in a slash, as in Shell; a file
                        // marked to be chosen has a tick before it.
                        auto name = entry.folder ? makeString(entry.name, '/')
                                    : marked(entry) ? makeString(u'\u2713', ' ', entry.name)
                                                    : entry.name;
                        drawText(context,
                                 StringTruncator::rightTruncate(name, available - sizeWidth, font),
                                 row.left() + textInset, y, pressed ? barFace : barMark);
                    });
        GraphicsContextSkia context(canvas, RenderingMode::Unaccelerated,
                                    RenderingPurpose::Unspecified);
        // The folder's path, its end when it is long.
        auto title = SkIRect::MakeXYWH(margin, gap, list.width(), button);
        float titleWidth = 0;
        drawText(context, StringTruncator::leftTruncate(m_folder, title.width(), font, titleWidth),
                 title.left(), baseline(title), barMark);
        // Under ".." alone, why there is nothing to choose.
        if (m_entries.size() <= (m_folder == rootFolder ? 0u : 1u)) {
            auto note = SkIRect::MakeXYWH(list.left(), m_list.bottom(list), list.width(), button);
            if (note.bottom() <= list.bottom())
                drawText(context, m_unreadable ? "Cannot read this folder"_s : "Nothing here"_s,
                         note.left() + textInset, baseline(note), labelMark);
        }
        if (hasButton())
            drawTextButton(canvas, context, chooseButton(width, height), buttonLabel(),
                           m_list.pressed() == panelTarget,
                           folders() ? m_folder != rootFolder : !m_chosen.isEmpty());
    }

    void handle(const user_event &event, int width, int height) final {
        if (event.type == USER_EVENT_KEY && (event.flags & USER_EVENT_DOWN) &&
            event.code == keyBackspace) {
            up();
            return;
        }
        int chosen = m_list.handle(event, area(width, height), [&](int x, int y) {
            if (onCloseButton(width, x, y)) return closeTarget;
            auto choose = chooseButton(width, height).makeOutset(gap / 2, gap / 2);
            return hasButton() && choose.contains(x, y) ? panelTarget : noTarget;
        });
        if (chosen == closeTarget) cancel();
        else if (chosen == panelTarget) {
            if (folders()) {
                if (m_folder != rootFolder) choose({m_folder});
            } else if (!m_chosen.isEmpty()) choose(m_chosen);
        } else if (chosen >= 0) take(m_entries[chosen]);
    }

    // The control hears it once the panel taking its place is open: its
    // cancel event's script may open one too.
    void dismiss() final {
        if (RefPtr chooser = close())
            callOnMainRunLoop(
                [chooser = chooser.releaseNonNull()] { chooser->cancelFileChoosing(); });
    }

private:
    const FileChooserSettings &settings() const { return m_chooser->settings(); }

    bool folders() const { return settings().allowsDirectories; }

    bool several() const { return settings().allowsMultipleFiles && !folders(); }

    bool hasButton() const { return folders() || several(); }

    String buttonLabel() const {
        if (folders()) return "CHOOSE THIS FOLDER"_s;
        return m_chosen.isEmpty() ? "CHOOSE"_s : makeString("CHOOSE "_s, m_chosen.size());
    }

    bool marked(const FolderEntry &entry) const {
        return several() &&
               m_chosen.contains(FileSystem::pathByAppendingComponent(m_folder, entry.name));
    }

    // Where the rows go: below the folder's path, left of the close button's
    // column, above the Choose button.
    SkIRect area(int width, int height) const {
        int top = gap + rowPitch;
        int bottom = (hasButton() ? chooseButton(width, height).top() : height) - gap;
        return SkIRect::MakeLTRB(margin, top, contentRight(width), std::max(top + 1, bottom));
    }

    SkIRect chooseButton(int width, int height) const {
        int buttonWidth = textButtonWidth(buttonLabel());
        return SkIRect::MakeXYWH(width - margin - buttonWidth, height - space - button,
                                 buttonWidth, button);
    }

    // Whether a file may be what the control asks for (its accept
    // attribute): its extension is listed, or its type is, as far as the
    // browser knows types (MIMETypeRegistrySOS2.cpp). One of a type it does
    // not know may be one of the types asked for.
    bool accepts(const String &name) const {
        auto &types = settings().acceptMIMETypes;
        auto &extensions = settings().acceptFileExtensions;
        if (types.isEmpty() && extensions.isEmpty()) return true;
        size_t dot = name.reverseFind('.');
        if (dot == notFound || !dot) return !types.isEmpty();
        auto extension = name.substring(dot).convertToASCIILowercase();
        if (extensions.contains(extension)) return true;
        auto type = MIMETypeRegistry::mimeTypeForExtension(StringView(extension).substring(1));
        if (type.isEmpty()) return !types.isEmpty();
        for (auto &accepted : types) {
            if (accepted == type) return true;
            if (accepted.endsWith("/*"_s) &&
                type.startsWith(StringView(accepted).left(accepted.length() - 1)))
                return true;
        }
        return false;
    }

    static constexpr auto rootFolder = "/data"_s;

    static bool inAllowedRoot(const String &folder) {
        if (folder == rootFolder) return true;
        if (!folder.startsWith("/data/"_s)) return false;
        StringView rest = StringView(folder).substring(6);
        if (rest.isEmpty()) return false;
        bool first = true;
        while (!rest.isEmpty()) {
            size_t slash = rest.find('/');
            StringView segment = slash == notFound ? rest : rest.left(slash);
            if (segment.isEmpty() || segment == "."_s || segment == ".."_s) return false;
            if (first) {
                if (hiddenEntry(rootFolder, segment.toString())) return false;
                first = false;
            }
            if (slash == notFound) break;
            rest = rest.substring(slash + 1);
        }
        return true;
    }

    // Internal browser profile directories and databases under /data must not
    // be exposed to pages through the file chooser.
    static bool hiddenEntry(const String &folder, const String &name) {
        if (name == "."_s || name == ".."_s) return true;
        if (folder != rootFolder) return false;
        return name == "saved"_s || name == "opfs"_s || name == "caches"_s ||
               name == "serviceworkers"_s || name == "temporary"_s || name == "notifications"_s ||
               name.startsWith("profile.db"_s) || name.endsWith(".db"_s) ||
               name.endsWith(".db-journal"_s) || name.endsWith(".db-wal"_s) ||
               name.endsWith(".db-shm"_s);
    }

    // Lists a folder within /data, the one it came from (a name in it) active.
    // A folder that went meanwhile shows /data instead.
    void show(const String &folder, const String &from = {}) {
        if (!inAllowedRoot(folder)) return show(rootFolder);
        DIR *directory = opendir(folder.utf8().data());
        if (!directory && folder != rootFolder) return show(rootFolder);
        m_folder = m_lastFolder = folder;
        m_unreadable = !directory;
        m_entries.clear();
        if (folder != rootFolder) m_entries.append({".."_s, true});
        size_t first = m_entries.size();
        while (auto *found = directory ? readdir(directory) : nullptr) {
            auto name = String::fromUTF8(found->d_name);
            if (name.isEmpty() || hiddenEntry(folder, name)) continue;
            struct stat info;
            bool haveStat = false;
            auto path = FileSystem::pathByAppendingComponent(folder, name).utf8();
            bool isFolder = found->d_type == DT_DIR;
            if (found->d_type == DT_UNKNOWN) {
                haveStat = !stat(path.data(), &info);
                isFolder = haveStat && S_ISDIR(info.st_mode);
            }
            if (!isFolder && (folders() || !accepts(name))) continue;
            FolderEntry entry{name, isFolder};
            if (!isFolder && (haveStat || !stat(path.data(), &info))) entry.size = info.st_size;
            m_entries.append(WTF::move(entry));
        }
        if (directory) closedir(directory);
        std::sort(m_entries.begin() + first, m_entries.end(), [](auto &a, auto &b) {
            return a.folder != b.folder ? a.folder : codePointCompareLessThan(a.name, b.name);
        });
        int active = noTarget;
        for (size_t i = first; !from.isNull() && i < m_entries.size(); ++i)
            if (m_entries[i].folder && m_entries[i].name == from) active = i;
        m_list.reset(m_entries.size(), active);
    }

    void up() {
        if (m_folder == rootFolder) return;
        show(FileSystem::parentPath(m_folder), FileSystem::pathFileName(m_folder));
    }

    // A row tapped, or taken with Enter: a folder opens; a file is chosen,
    // or for several marked or unmarked.
    void take(const FolderEntry &entry) {
        if (entry.folder) {
            if (entry.name == ".."_s) up();
            else show(FileSystem::pathByAppendingComponent(m_folder, entry.name));
            return;
        }
        auto path = FileSystem::pathByAppendingComponent(m_folder, entry.name);
        if (!several()) return choose({path});
        if (!m_chosen.removeFirst(path)) m_chosen.append(path);
        panelChanged = true;
    }

    // Closes the panel, letting go of its chooser.
    RefPtr<FileChooser> close() {
        if (!isOpen()) return nullptr;
        openPanel = nullptr;
        return std::exchange(m_chooser, nullptr);
    }

    // The control hears it now, as it would from a chooser of the system's:
    // its input and change events, or its cancel event.
    void choose(Vector<String> paths) {
        if (RefPtr chooser = close()) chooser->chooseFiles(paths);
    }

    void cancel() {
        if (RefPtr chooser = close()) chooser->cancelFileChoosing();
    }

    RefPtr<FileChooser> m_chooser; // while open
    String m_folder, m_lastFolder = downloadsFolder;
    bool m_unreadable = false;
    Vector<FolderEntry> m_entries; // ".." first but at the top, folders, then files
    Vector<String> m_chosen; // for several: the files marked, in the order marked
    RowList m_list;
};
}

void openFileChooser(FileChooser &chooser, Document *document) {
    static auto &panel = *new FileChooserPanel;
    panel.open(chooser, document);
}
}
