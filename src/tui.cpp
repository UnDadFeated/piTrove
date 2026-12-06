#include "tui.h"
#include "config_editor.h"
#include "config_text.h"
#include "util.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <shared_mutex>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace {

class Terminal {
public:
    Terminal() {
        if (tcgetattr(STDIN_FILENO, &original) != 0) return;
        auto raw = original;
        // Handle Ctrl+C as a key so stack unwinding always restores the terminal.
        raw.c_lflag &= ~(ICANON | ECHO | ISIG);
        raw.c_iflag &= ~IXON;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        active = tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0;
        if (active) std::fputs("\033[?1049h\033[?25l\033[0m\033[H\033[2J", stdout);
    }

    ~Terminal() {
        if (!active) return;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
        std::fputs("\033[0m\033[?25h\033[?1049l", stdout);
        std::fflush(stdout);
    }

    bool active = false;
private:
    termios original{};
};

enum Key { Up = 256, Down, Left, Right, PageUp, PageDown };

int read_byte(unsigned char& out, int timeout_ms) {
    if (timeout_ms >= 0) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        int rc;
        do { rc = poll(&fd, 1, timeout_ms); } while (rc < 0 && errno == EINTR);
        if (rc < 1) return 0;
    }
    ssize_t n;
    do { n = read(STDIN_FILENO, &out, 1); } while (n < 0 && errno == EINTR);
    return n == 1 ? 1 : -1;
}

int read_key() {
    unsigned char ch = 0;
    if (read_byte(ch, -1) != 1) return -1;
    if (ch != 27) return ch;
    unsigned char next = 0;
    if (read_byte(next, 35) != 1) return 27;
    if (next == 'O') {
        unsigned char code = 0;
        if (read_byte(code, 35) != 1) return 27;
        switch (code) {
            case 'A': return Up;
            case 'B': return Down;
            case 'C': return Right;
            case 'D': return Left;
        }
        return 0;
    }
    if (next != '[') return 0;
    std::string seq;
    for (int i = 0; i < 32; ++i) {
        unsigned char b = 0;
        if (read_byte(b, 35) != 1) break;
        seq.push_back(static_cast<char>(b));
        if (b >= 0x40 && b <= 0x7e) break;
    }
    if (seq == "A") return Up;
    if (seq == "B") return Down;
    if (seq == "C") return Right;
    if (seq == "D") return Left;
    if (seq == "5~") return PageUp;
    if (seq == "6~") return PageDown;
    return 0;
}

void row(std::string_view text, size_t width, const char* style = "") {
    std::fputs(style, stdout);
    size_t used = 0;
    for (size_t i = 0; i < text.size() && used < width; ) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            // Strip ASCII control characters (including ESC 0x1b) and DEL.
            std::fputc((c < 0x20 || c == 0x7f) ? '?' : c, stdout);
            ++i;
            ++used;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xe0) == 0xc0 && i + 1 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            if ((c1 & 0xc0) == 0x80) {
                cp = ((c & 0x1fu) << 6) | (c1 & 0x3fu);
                if (cp >= 0x80) len = 2;
            }
        } else if ((c & 0xf0) == 0xe0 && i + 2 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(text[i + 2]);
            if ((c1 & 0xc0) == 0x80 && (c2 & 0xc0) == 0x80) {
                cp = ((c & 0x0fu) << 12) | ((c1 & 0x3fu) << 6) | (c2 & 0x3fu);
                if (cp >= 0x800 && !(cp >= 0xd800 && cp <= 0xdfff)) len = 3;
            }
        } else if ((c & 0xf8) == 0xf0 && i + 3 < text.size()) {
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(text[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(text[i + 3]);
            if ((c1 & 0xc0) == 0x80 && (c2 & 0xc0) == 0x80 && (c3 & 0xc0) == 0x80) {
                cp = ((c & 0x07u) << 18) | ((c1 & 0x3fu) << 12) | ((c2 & 0x3fu) << 6) | (c3 & 0x3fu);
                if (cp >= 0x10000 && cp <= 0x10ffff) len = 4;
            }
        }
        // Reject invalid UTF-8 sequences and C1 control codes (U+0080..U+009F, incl. 8-bit CSI).
        if (len > 0 && !(cp >= 0x80 && cp <= 0x9f)) {
            std::fwrite(text.data() + i, 1, len, stdout);
            i += len;
        } else {
            std::fputc('?', stdout);
            ++i;
        }
        ++used;
    }
    std::fputs("\033[0m\033[K\n", stdout);
}

} // namespace

void config_wizard(const std::string& path) {
    bool saved_changes = false;
    {
    Terminal terminal;
    if (!terminal.active) {
        std::fputs("The configuration editor requires an interactive terminal.\n", stderr);
        return;
    }

    std::vector<config_editor::FieldView> entries;
    std::string original_revision;
    {
        std::shared_lock lock(g_config_mtx);
        entries = config_editor::fields(g_cfg);
        original_revision = config_editor::revision(g_cfg);
    }
    if (entries.empty()) return;
    const auto defaults = config_editor::fields(Config{});
    std::map<std::string, std::string> edits;
    std::optional<std::string> input;
    std::string message;
    size_t selection = 0, first = 0;
    const auto change = [&](const config_editor::FieldView& field, const std::string& value) {
        edits.erase("clear." + field.id);
        if ((!field.secret && value == field.value) || (field.secret && value.empty())) edits.erase(field.id);
        else edits[field.id] = value;
    };

    while (true) {
        winsize size{};
        (void)ioctl(STDIN_FILENO, TIOCGWINSZ, &size);
        const size_t width = size.ws_col > 1 ? size.ws_col - 1 : 79;
        const size_t visible = size.ws_row > 9 ? size.ws_row - 9 : 1;
        if (selection < first) first = selection;
        if (selection >= first + visible) first = selection - visible + 1;

        const auto& chosen = entries[selection];
        std::fputs("\033[H\033[2J", stdout);
        row("piTrove " VERSION " configuration", width, "\033[1m");
        row(chosen.group + "  |  " + std::to_string(selection + 1) + "/" + std::to_string(entries.size()), width);
        row("", width);
        for (size_t index = first; index < std::min(first + visible, entries.size()); ++index) {
            const auto& field = entries[index];
            auto value = field.secret ? (field.configured ? "[configured]" : "[empty]") : field.value;
            const auto edited = edits.find(field.id);
            const bool cleared = edits.contains("clear." + field.id);
            if (cleared) value = "[clear on save]";
            else if (edited != edits.end()) value = field.secret ? "[new value]" : edited->second;
            const auto label = (index == selection ? "> " : "  ") + field.label;
            row(label + (cleared || edited != edits.end() ? " *  " : "    ") + value,
                width, index == selection ? "\033[7m" : "");
        }
        row("", width);
        row(chosen.help, width);
        if (input) {
            std::string shown = chosen.secret ? std::string(std::min(input->size(), width), '*') : *input;
            const size_t avail = width > 7 ? width - 7 : 0;
            if (!chosen.secret && avail > 0 && shown.size() > avail) {
                size_t start = shown.size() - avail;
                while (start < shown.size() && (static_cast<unsigned char>(shown[start]) & 0xc0) == 0x80) ++start;
                shown = shown.substr(start);
            }
            row("Value: " + shown, width);
            row(chosen.type == "list" ? R"(Enter sets JSON list (e.g. ["a","b"])   Esc cancels)" : "Enter sets value   Esc cancels", width);
        } else {
            row("Up/Down   PgUp/PgDn   Left/Right section   Enter edit   Space next value", width);
            row("S save (run 'pitrove restart' to apply)   Q quit   R reset section   X clear secret", width);
        }
        row(message, width);
        std::fflush(stdout);

        const int key = read_key();
        if (key < 0 || key == 3 || key == 4) return;
        message.clear();
        if (input) {
            if (key == 27) input.reset();
            else if (key == '\r' || key == '\n') {
                change(chosen, *input);
                input.reset();
            } else if (key == 8 || key == 127) {
                if (!input->empty()) {
                    do {
                        const auto last = static_cast<unsigned char>(input->back());
                        input->pop_back();
                        if ((last & 0xc0) != 0x80) break;
                    } while (!input->empty());
                }
            } else if (key >= 32 && key < 256 && key != 127 && input->size() < 32768) {
                input->push_back(static_cast<char>(key));
            }
            continue;
        }
        if (key == 'q' || key == 'Q') return;
        if (key == Up && selection > 0) --selection;
        if (key == Down && selection + 1 < entries.size()) ++selection;
        if (key == PageUp) selection -= std::min(selection, visible);
        if (key == PageDown) selection = std::min(selection + visible, entries.size() - 1);
        if (key == Left) {
            if (selection > 0) --selection;
            while (selection > 0 && entries[selection - 1].group == entries[selection].group) --selection;
        }
        if (key == Right) {
            while (selection + 1 < entries.size() && entries[selection].group == chosen.group) {
                if (entries[selection + 1].group != chosen.group) { ++selection; break; }
                ++selection;
            }
        }
        if ((key == 'x' || key == 'X') && chosen.secret) {
            edits.erase(chosen.id);
            if (chosen.configured) edits["clear." + chosen.id] = "1";
        }
        if (key == 'r' || key == 'R') {
            for (size_t index = 0; index < entries.size(); ++index) {
                const auto& field = entries[index];
                if (field.group == chosen.group && !field.secret) change(field, defaults[index].value);
            }
            message = "Defaults staged for this section. Save to apply.";
        }
        if (key == '\r' || key == '\n' || key == ' ') {
            const auto found = edits.find(chosen.id);
            const std::string value = found == edits.end() ? chosen.value : found->second;
            if (chosen.type == "boolean") change(chosen, value == "true" ? "false" : "true");
            else if (key == ' ' && !chosen.choices.empty()) {
                const auto old = std::find(chosen.choices.begin(), chosen.choices.end(), value);
                const auto next = old == chosen.choices.end() ? old : std::next(old);
                change(chosen, next == chosen.choices.end() ? chosen.choices.front() : *next);
            } else if (key != ' ') input = chosen.secret ? "" : value;
        }
        if (key == 's' || key == 'S') {
            if (edits.empty()) return;
            std::lock_guard lock(g_config_mtx);
            Config disk_cfg;
            if (file_exists(path) && disk_cfg.load(path) && config_editor::revision(disk_cfg) != original_revision) {
                message = "Configuration changed on disk while editing. Quit and reopen to avoid overwriting changes.";
                continue;
            }
            edits["revision"] = original_revision;
            const auto result = config_editor::apply(g_cfg, edits, path);
            edits.erase("revision");
            if (result.status == 200) {
                saved_changes = !result.changed.empty();
                g_config_changed.store(saved_changes);
                break;
            }
            const auto quote = result.body.find(':');
            message = quote != result.body.npos && result.body.ends_with('}')
                ? config_text::decode(std::string_view(result.body).substr(quote + 1, result.body.size() - quote - 2)).value_or(result.body)
                : result.body;
        }
    }
    }
    if (saved_changes) {
        std::fputs("Configuration saved. Run 'pitrove restart' to apply changes to the running frame.\n", stdout);
        std::fflush(stdout);
    }
}
