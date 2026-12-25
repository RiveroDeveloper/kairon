// Interfaz de terminal de Kairon: muestra los bloques reales del sistema de archivos.
#include "cowfs.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ftxui/ftxui.hpp>
#include <iostream>
#include <sstream>

using namespace cowfs;
namespace ui = ftxui;

namespace {

// -------------------------------------------------------------------- Colores

struct Rgb {
    float r, g, b;
};
Rgb mix(Rgb a, Rgb b, float t) {
    t = std::clamp(t, 0.f, 1.f);
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}
ui::Color paint(Rgb c) {
    return ui::Color::RGB(static_cast<uint8_t>(c.r), static_cast<uint8_t>(c.g), static_cast<uint8_t>(c.b));
}

constexpr Rgb BASE{24, 22, 29};
constexpr Rgb PANE{34, 31, 41};      // Cristal de la versión elegida
constexpr Rgb LINE{66, 61, 78};
constexpr Rgb INK{226, 221, 234};
constexpr Rgb SOFT{154, 146, 168};
constexpr Rgb FAINT{104, 97, 118};
constexpr Rgb FADED{45, 41, 54};     // Bloque que la versión elegida no usa
constexpr Rgb SHARED{82, 86, 118};   // Bloque heredado
constexpr Rgb COPIED{158, 92, 128};  // Bloque copiado al escribir
constexpr Rgb WHITE{255, 255, 255};

// --------------------------------------------------------------------- Modelo

struct FileView {
    std::string name;
    size_t current = 0;
    std::vector<VersionInfo> versions;
    std::vector<std::string> contents;
};

// Una pieza es un mismo bloque visto en versiones consecutivas.
struct Piece {
    size_t block = NO_BLOCK;
    float row = 0;
    float from = 0, to = 0;  // Columnas [from, to)
    std::string text;
};

// Una versión (o el borrador) con la fila que ocupa cada uno de sus bloques.
struct Column {
    size_t parent = 0;
    std::string text;
    std::vector<size_t> blocks, lengths, rows;
};

struct Command {
    const char* name;
    const char* argument;
    const char* help;
};
const std::vector<Command> COMMANDS = {
    {"edit", "", "Edit the selected version"},
    {"use", "[version]", "Go back to a version, keep the newer ones"},
    {"rollback", "[version]", "Go back to a version, delete the newer ones"},
    {"gc", "", "Clean up blocks that no version uses"},
    {"new", "<name>", "Create a file"},
    {"open", "<name>", "Switch to another file"},
    {"delete", "<name>", "Delete a file and its history"},
    {"tour", "", "Learn how it works in one minute"},
    {"quit", "", "Save the disk and exit"},
};

struct Hit {
    ui::Box box;
    enum Kind { VERSION, BLOCK, FILE } kind;
    size_t value;
};

std::string plural(size_t n, const std::string& word) {
    return std::to_string(n) + " " + word + (n == 1 ? "" : "s");
}

// Glifos imprimibles de un bloque; un carácter UTF-8 puede quedar partido entre dos.
std::vector<std::string> glyphs(const std::string& bytes) {
    std::vector<std::string> out;
    for (size_t i = 0; i < bytes.size();) {
        const auto c = static_cast<unsigned char>(bytes[i]);
        const size_t length = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
        bool valid = length > 0 && i + length <= bytes.size();
        for (size_t k = 1; valid && k < length; ++k) valid = (static_cast<unsigned char>(bytes[i + k]) & 0xC0) == 0x80;
        const std::string glyph = valid ? bytes.substr(i, length) : "";
        const int width = valid && c >= 0x20 && c != 0x7F ? ui::string_width(glyph) : -1;
        if (width == 1) out.push_back(glyph);
        else if (width == 2) { out.push_back(glyph); out.push_back(""); }
        else if (width != 0) out.push_back(valid ? " " : "·");
        i += valid ? length : 1;
    }
    while (!out.empty() && out.back() == " ") out.pop_back();
    return out;
}

class Session {
public:
    Session(const std::string& disk, size_t disk_size, size_t block_size, bool animate)
        : motion(animate), disk_path(disk), fs(disk, disk_size, block_size) {
        std::vector<std::string> names;
        fs.list_files(names);
        if (names.empty()) {
            add_sample();
            is_new = true;
        }
        reload();
        selected = file().current;
        settle();
    }

    // --- Consultas
    const std::string& path() const { return disk_path; }
    bool has_file() const { return active < files.size(); }
    const FileView& file() const {
        static const FileView none;
        return has_file() ? files[active] : none;
    }
    size_t block_size() const { return fs.get_block_size(); }
    const std::vector<Block>& blocks() const { return shown_blocks; }
    size_t columns() const { return layout.size(); }
    size_t rows() const { return row_count; }
    size_t selected_column() const { return editing ? file().versions.size() : selected ? selected - 1 : 0; }

    const Column& column(size_t index) const {
        static const Column none;
        return index < layout.size() ? layout[index] : none;
    }
    bool uses(size_t index, size_t block) const {
        const auto& map = column(index).blocks;
        return std::find(map.begin(), map.end(), block) != map.end();
    }
    bool copied_in(size_t index, size_t block) const {
        const size_t parent = column(index).parent;
        return block == NO_BLOCK || parent == 0 || !uses(parent - 1, block);
    }
    size_t copied_count(size_t index) const {
        const auto& map = column(index).blocks;
        return static_cast<size_t>(std::count_if(map.begin(), map.end(), [&](size_t b) { return copied_in(index, b); }));
    }

    float progress() const {
        if (!motion) return 1;
        const std::chrono::duration<float> elapsed = std::chrono::steady_clock::now() - started;
        return std::min(1.f, elapsed.count() / 0.65f);
    }

    // --- Acciones
    void select(size_t version) {
        if (editing || version < 1 || version > file().versions.size() || version == selected) return;
        begin();
        selected = version;
        finish();
    }
    void appear() {  // El mapa entra fundiéndose
        settle();
        before.clear();
        finish();
        fade_in = true;
    }
    void switch_file(size_t index) {
        if (editing || index >= files.size() || index == active) return;
        begin();
        before.clear();
        active = index;
        selected = file().current;
        finish();
        fade_in = true;
    }
    void edit() {
        if (!has_file()) { say("Create a file first: /new notes.txt", true); return; }
        begin();
        draft = selected ? file().contents[selected - 1] : "";
        draft_base = selected;
        editing = true;
        update_draft();
        finish();
    }
    void cancel_edit() {
        begin();
        editing = false;
        finish();
        say("Edit discarded");
    }
    void update_draft() {
        const fd_t fd = fs.open(file().name, FileMode::READ);
        draft_map = fs.preview_write(fd, draft_base, draft.data(), draft.size());
        fs.close(fd);
        arrange();
    }
    void save_edit() {
        const size_t count = file().versions.size();
        update_draft();
        begin();
        const fd_t fd = fs.open(file().name, FileMode::WRITE);
        // Editar una versión antigua abre una rama desde ella.
        const size_t previous = file().current;
        if (draft_base && draft_base != previous) fs.revert_to_version(fd, draft_base);
        const bool ok = fs.write(fd, draft.data(), draft.size()) >= 0;
        if (!ok && draft_base != previous) fs.revert_to_version(fd, previous);
        fs.close(fd);
        if (!ok) { fail(); return; }  // El borrador sigue abierto
        editing = false;
        store();
        selected = file().current;
        finish();
        if (file().versions.size() == count) { say("Nothing changed, so no version was created"); return; }
        const size_t copied = copied_count(selected - 1);
        const size_t shared = column(selected - 1).blocks.size() - copied;
        say("Saved v" + std::to_string(selected) + ". Wrote " + plural(copied, "new block") +
            (shared ? " and reused " + std::to_string(shared) : ""));
    }

    // Devuelve false cuando hay que salir.
    bool run(const std::string& line) {
        std::istringstream words(line);
        std::string name, argument;
        words >> name;
        std::getline(words >> std::ws, argument);
        while (!argument.empty() && argument.back() == ' ') argument.pop_back();
        if (!name.empty() && name[0] == '/') name.erase(0, 1);

        if (name == "quit") return false;
        if (name == "edit") edit();
        else if (name == "use" || name == "rollback") go_back(name == "rollback", argument);
        else if (name == "gc") collect();
        else if (name == "new") create(argument);
        else if (name == "open") open(argument);
        else if (name == "delete") erase(argument);
        else say("Unknown command. Type / to see them all", true);
        return true;
    }

    // Versión a la que apunta un argumento como "2" o "v2"; vacío es la elegida.
    size_t version_argument(std::string text) const {
        if (text.empty()) return selected;
        if (text[0] == 'v') text.erase(0, 1);
        if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string::npos) return 0;
        const size_t version = std::stoul(text);
        return version <= file().versions.size() ? version : 0;
    }

    void say(const std::string& text, bool error = false) {
        message = text;
        message_is_error = error;
    }

    std::vector<Piece> pieces() const {
        std::vector<Piece> out;
        for (size_t c = 0; c < layout.size(); ++c) {
            const Column& each = layout[c];
            size_t offset = 0;
            for (size_t i = 0; i < each.blocks.size(); ++i) {
                const size_t block = each.blocks[i];
                const auto start = static_cast<float>(c);
                const auto open = std::find_if(out.begin(), out.end(), [&](const Piece& p) {
                    return block != NO_BLOCK && p.block == block && p.to == start;
                });
                if (open != out.end()) open->to += 1;
                else out.push_back({block, static_cast<float>(each.rows[i]), start, start + 1, each.text.substr(offset, each.lengths[i])});
                offset += each.lengths[i];
            }
        }
        return out;
    }

    std::vector<FileView> files;
    size_t active = 0;
    size_t selected = 0;
    bool editing = false;
    bool is_new = false;  // Disco recién creado con el ejemplo
    std::string draft;
    std::string message;
    bool message_is_error = false;
    bool motion;

    // Estado anterior, para animar desde él
    std::vector<Piece> before;
    std::vector<Block> before_blocks;
    size_t before_column = 0;
    bool fade_in = false;
    std::chrono::steady_clock::time_point started;

private:
    void begin() {
        errors.str("");
        message.clear();
        before = pieces();
        before_blocks = shown_blocks;
        before_column = selected_column();
        fade_in = false;
    }
    void finish() {
        arrange();
        started = std::chrono::steady_clock::now();
    }
    // Da una fila a cada bloque. Los compartidos conservan la de su versión previa y
    // las copias ocupan la del bloque que sustituyen; si sobran, se abren filas nuevas.
    void arrange() {
        layout.clear();
        for (size_t i = 0; i < file().versions.size(); ++i) {
            const auto& v = file().versions[i];
            layout.push_back({v.prev_version, file().contents[i], v.blocks, v.lengths, {}});
        }
        if (editing) layout.push_back({draft_base, draft, draft_map.blocks, draft_map.lengths, {}});

        std::vector<size_t> order;  // Identificadores de fila, de arriba abajo
        const auto place = [&](size_t id) { return static_cast<size_t>(std::find(order.begin(), order.end(), id) - order.begin()); };
        size_t next_id = 0;
        for (auto& each : layout) {
            const Column none;
            const Column& parent = each.parent ? layout[each.parent - 1] : none;
            size_t behind = 0;  // Bloques de la versión previa ya superados
            size_t position = 0;
            for (size_t i = 0; i < each.blocks.size(); ++i) {
                size_t anchor = i;  // Próximo bloque compartido
                size_t anchor_at = parent.blocks.size();
                for (; anchor < each.blocks.size(); ++anchor) {
                    const auto found = std::find(parent.blocks.begin(), parent.blocks.end(), each.blocks[anchor]);
                    if (each.blocks[anchor] == NO_BLOCK || found == parent.blocks.end()) continue;
                    anchor_at = static_cast<size_t>(found - parent.blocks.begin());
                    break;
                }
                size_t id;
                if (anchor == i || behind < anchor_at) {
                    if (anchor == i) behind = anchor_at;
                    id = parent.rows[behind++];
                } else {
                    id = next_id++;
                    order.insert(order.begin() + static_cast<std::ptrdiff_t>(position), id);
                }
                each.rows.push_back(id);
                position = place(id) + 1;
            }
        }
        for (auto& each : layout) {
            for (auto& row : each.rows) row = place(row);
        }
        row_count = order.size();
    }
    void settle() {
        arrange();
        before = pieces();
        before_blocks = shown_blocks;
        before_column = selected_column();
        started = {};
    }
    void fail() {
        std::string text = errors.str();
        text = text.substr(0, text.find('\n'));
        if (text.rfind("Error: ", 0) == 0) text.erase(0, 7);
        say(text.empty() ? "That did not work" : text, true);
        settle();
    }
    void store() {
        const bool saved = fs.sync();
        reload();
        if (!saved) say("The change works, but the disk image could not be saved", true);
    }
    void reload() {
        const std::string name = file().name;
        std::vector<std::string> names;
        fs.list_files(names);
        files.clear();
        for (const auto& each : names) {
            const fd_t fd = fs.open(each, FileMode::READ);
            FileView view{each, fs.get_file_status(fd).current_version, fs.get_version_history(fd), {}};
            for (const auto& version : view.versions) {
                std::vector<uint8_t> bytes;
                fs.read_version(fd, version.version_number, bytes);
                view.contents.emplace_back(bytes.begin(), bytes.end());
            }
            fs.close(fd);
            files.push_back(std::move(view));
        }
        active = 0;
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i].name == name) active = i;
        }
        shown_blocks = fs.get_blocks();
        arrange();
    }

    void go_back(bool rollback, const std::string& argument) {
        const size_t version = version_argument(argument);
        if (version == 0) { say("There is no such version", true); return; }
        const size_t deleted = file().versions.size() - version;
        begin();
        const fd_t fd = fs.open(file().name, FileMode::WRITE);
        const bool ok = rollback ? fs.rollback_to_version(fd, version) : fs.revert_to_version(fd, version);
        fs.close(fd);
        if (!ok) { fail(); return; }
        store();
        selected = version;
        finish();
        const std::string label = "v" + std::to_string(version);
        if (!rollback) say(label + " is the current version again. The newer ones are still here");
        else if (deleted == 0) say(label + " is the last version, nothing to delete");
        else {
            const size_t loose = orphans();
            say("Back to " + label + ", deleted " + plural(deleted, "version") +
                (loose ? ". Run /gc to free " + plural(loose, "block") : ""));
        }
    }
    void collect() {
        const size_t loose = orphans();
        begin();
        fs.garbage_collect();
        store();
        finish();
        say(loose ? "Freed " + plural(loose, "block") : "Every block is in use, nothing to free");
    }
    void create(const std::string& name) {
        if (name.empty()) { say("Give the file a name: /new notes.txt", true); return; }
        for (const char c : name) {
            if (static_cast<unsigned char>(c) < 0x20) { say("Invalid filename", true); return; }
        }
        begin();
        const fd_t fd = fs.create(name);
        if (fd < 0) { fail(); return; }
        fs.close(fd);
        store();
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i].name == name) active = i;
        }
        selected = 0;
        edit();
        before.clear();
    }
    void open(const std::string& name) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i].name == name) { switch_file(i); return; }
        }
        say(name.empty() ? "Which file? /open notes.txt" : "File not found: " + name, true);
    }
    void erase(const std::string& name) {
        if (name.empty()) { say("Which file? /delete notes.txt", true); return; }
        begin();
        if (!fs.remove(name)) { say("File not found: " + name, true); return; }
        const bool was_open = file().name == name;
        store();
        if (was_open) selected = file().current;
        finish();
        const size_t loose = orphans();
        say("Deleted " + name + (loose ? ". Run /gc to free " + plural(loose, "block") : ""));
    }

public:
    // Bloques que harían falta si cada versión guardara su propia copia, menos los usados.
    size_t saved_by_sharing() const {
        size_t total = 0;
        for (const auto& b : shown_blocks) total += b.ref_count > 1 ? b.ref_count - 1 : 0;
        return total;
    }
    size_t orphans() const {
        return static_cast<size_t>(std::count_if(shown_blocks.begin(), shown_blocks.end(),
                                                 [](const Block& b) { return b.is_used && b.ref_count == 0; }));
    }

private:
    void write_sample(const std::string& name, const std::string& text, size_t base = 0) {
        const fd_t fd = fs.open(name, FileMode::CREATE);
        if (base) fs.revert_to_version(fd, base);
        fs.write(fd, text.data(), text.size());
        fs.close(fd);
    }
    void add_sample() {
        const auto page = [](const std::vector<std::string>& lines) {
            std::string out;
            for (const auto& line : lines) out += line + "\n";
            return out;
        };
        // Cada línea mide 64 bytes con su salto, justo un bloque del disco de ejemplo.
        std::vector<std::string> notes = {
            "Harbor log for December, kept by the night watch at north pier.",
            "Low tide at 06:40 under a clear sky, with no wind before eight.",
            "Two fishing boats left before sunrise and sailed to the island.",
            "The pier light is still out, so keep the spare lantern burning.",
            "Fog came in around nine and hid the breakwater until past noon.",
            "The water is at 14 degrees, one degree warmer than last winter.",
        };
        write_sample("harbor.txt", page(notes));
        notes[3] = "The pier light works again after the repair on Tuesday evening.";
        write_sample("harbor.txt", page(notes));
        notes.push_back("Five dolphins followed the ferry all the way into the old dock.");
        write_sample("harbor.txt", page(notes));
        notes[1] = "Low tide at 06:52 under grey clouds, and a swell from the west.";
        notes[4] = "Fog came in around ten, but the breakwater was clear by midday.";
        write_sample("harbor.txt", page(notes));
        std::vector<std::string> tasks = {
            "Print the new tide table and pin it to the harbor office gates.",
            "Call the lighthouse keeper about the hours for the holidays.",
        };
        write_sample("tasks.txt", page(tasks));
        tasks[1] = "Order a new lens for the pier light and check the old mounting.";
        write_sample("tasks.txt", page(tasks));
        fs.sync();
    }

    struct ErrorCapture {  // Los errores de la biblioteca se muestran en la interfaz
        std::ostringstream text;
        std::streambuf* original = std::cerr.rdbuf(text.rdbuf());
        ~ErrorCapture() { std::cerr.rdbuf(original); }
        std::string str() const { return text.str(); }
        void str(const std::string& value) { text.str(value); }
    };

    std::string disk_path;
    COWFileSystem fs;
    ErrorCapture errors;
    std::vector<Block> shown_blocks;
    VersionInfo draft_map;
    std::vector<Column> layout;
    size_t row_count = 0;
    size_t draft_base = 0;
};

// --------------------------------------------------------------------- Dibujo

struct Shared {  // Lo que comparten el dibujo y los eventos
    std::vector<Hit> hits;
    size_t hover = NO_BLOCK;
    size_t rollback_target = 0;  // Vista previa de /rollback
    enum Focus { ALL, VERSIONS, BLOCKS, DISK } focus = ALL;  // Zona que explica el recorrido
    int scroll = 0;
    int max_scroll = 0;
    float width_from = 0, width_to = 0, offset_from = 0, offset_to = 0;
    std::chrono::steady_clock::time_point layout_of{};
    int layout_box = 0;
};

class Stage : public ui::Node {
public:
    Stage(const Session& session, Shared& state) : s(session), shared(state) {}

    void ComputeRequirement() override {
        requirement_.min_x = 40;
        requirement_.min_y = 10;
        requirement_.flex_grow_x = requirement_.flex_grow_y = 1;
        requirement_.flex_shrink_x = requirement_.flex_shrink_y = 1;
    }

    void Render(ui::Screen& target) override {
        screen = &target;
        t = s.progress();
        ease = 1 - std::pow(1 - t, 4.f);
        left = box_.x_min + 2;
        width = box_.x_max - left - 1;
        if (width < 20 || box_.y_max - box_.y_min < 10) return;

        const int per_line = std::max(8, width / 2 / 8 * 8);
        const auto lines_for = [&](size_t count) { return static_cast<int>((count + static_cast<size_t>(per_line) - 1) / static_cast<size_t>(per_line)); };
        disk_lines = lines_for(s.blocks().size());
        // En ventanas bajas el disco solo muestra hasta su último bloque ocupado.
        const bool compact = box_.y_max - box_.y_min < 24;
        if (compact) {
            size_t last = 0;
            for (size_t i = 0; i < s.blocks().size(); ++i) {
                if (s.blocks()[i].is_used) last = i + 1;
            }
            disk_lines = std::min(disk_lines, std::max(2, lines_for(last)));
        }
        header_top = box_.y_min;
        disk_top = box_.y_max - disk_lines + 1;
        map_top = box_.y_min + (compact ? 2 : 3);
        info_line = disk_top - (compact ? 2 : 3);
        map_bottom = info_line - 2;

        layout();
        draw_pane();
        draw_pieces();
        draw_headers();
        draw_info(info_line);
        draw_disk(per_line);
        spotlight();
        if (t < 1) ui::animation::RequestAnimationFrame();
    }

private:
    void layout() {
        const size_t count = std::max<size_t>(1, s.columns());
        const float natural = std::clamp(static_cast<float>(width) / static_cast<float>(count), 16.f, 38.f);
        column = std::floor(natural);
        const float needed = column * static_cast<float>(count);
        // La versión elegida siempre queda a la vista.
        float offset = shared.offset_to;
        const float start = column * static_cast<float>(s.selected_column());
        offset = std::min(offset, start);
        offset = std::max(offset, start + column - static_cast<float>(width));
        offset = std::clamp(offset, 0.f, std::max(0.f, needed - static_cast<float>(width)));
        if (shared.layout_of != s.started || shared.layout_box != width) {
            const bool first = shared.width_to == 0 || shared.layout_box != width;
            shared.width_from = first ? column : shared.width_to;
            shared.offset_from = first ? offset : shared.offset_to;
            shared.layout_of = s.started;
            shared.layout_box = width;
        }
        shared.width_to = column;
        shared.offset_to = offset;
        column = shared.width_from + (column - shared.width_from) * ease;
        scroll_x = shared.offset_from + (offset - shared.offset_from) * ease;

        const size_t rows = std::max<size_t>(1, s.rows());
        const int available = std::max(2, map_bottom - map_top + 1);
        stride = std::clamp(available / static_cast<int>(rows), 1, 4);
        shared.max_scroll = std::max(0, static_cast<int>(rows) - available / stride);
        shared.scroll = std::clamp(shared.scroll, 0, shared.max_scroll);
    }

    // Atenúa todo menos la zona que se está explicando.
    void spotlight() {
        if (shared.focus == Shared::ALL) return;
        const int from = shared.focus == Shared::VERSIONS ? header_top : shared.focus == Shared::BLOCKS ? map_top : disk_top - 1;
        const int to = shared.focus == Shared::VERSIONS ? header_top + 1 : shared.focus == Shared::BLOCKS ? info_line : box_.y_max;
        for (int y = box_.y_min; y <= box_.y_max; ++y) {
            if (y >= from && y <= to) continue;
            for (int x = box_.x_min; x <= box_.x_max; ++x) {
                auto& cell = screen->CellAt(x, y);
                cell.foreground_color = ui::Color::Interpolate(0.72f, cell.foreground_color, paint(BASE));
                if (cell.background_color != ui::Color(ui::Color::Default)) {
                    cell.background_color = ui::Color::Interpolate(0.72f, cell.background_color, paint(BASE));
                }
            }
        }
    }

    float x_of(float c) const { return static_cast<float>(left) + c * column - scroll_x; }
    int y_of(float row) const { return map_top + static_cast<int>(std::lround((row - static_cast<float>(shared.scroll)) * static_cast<float>(stride))); }
    float pane_column() const {
        const auto from = static_cast<float>(s.before_column);
        return from + (static_cast<float>(s.selected_column()) - from) * ease;
    }

    void put(int x, int y, const std::string& glyph, Rgb color, bool bold = false) {
        if (x < left || x >= left + width) return;
        auto& cell = screen->CellAt(x, y);
        cell.character = glyph;
        cell.foreground_color = paint(color);
        cell.bold = bold;
    }
    int text(int x, int y, const std::string& value, Rgb color, bool bold = false, int limit = 10000) {
        for (const auto& glyph : glyphs(value)) {
            if (limit-- <= 0) break;
            put(x++, y, glyph, color, bold);
        }
        return x;
    }

    void draw_pane() {
        if (s.columns() == 0) return;
        pane_from = static_cast<int>(std::lround(x_of(pane_column()))) - 1;
        pane_to = static_cast<int>(std::lround(x_of(pane_column() + 1))) - 1;
        for (int y = header_top; y <= map_bottom; ++y) {
            for (int x = std::max(pane_from, left - 1); x < std::min(pane_to, left + width); ++x) {
                screen->CellAt(x, y).background_color = paint(PANE);
            }
        }
    }

    // Color de un bloque visto desde una versión.
    Rgb tone(const Piece& piece, size_t from_column) const {
        const bool used = piece.block == NO_BLOCK ? static_cast<size_t>(piece.from) == from_column
                                                  : s.uses(from_column, piece.block);
        if (!used) return FADED;
        return s.copied_in(from_column, piece.block) ? COPIED : SHARED;
    }

    void draw_pieces() {
        const auto after = s.pieces();
        const auto same = [](const Piece& a, const Piece& b) {
            return a.block == b.block && a.from == b.from && (a.block != NO_BLOCK || a.row == b.row);
        };
        // Lo que desaparece se funde con el fondo.
        if (t < 1) {
            for (const auto& old : s.before) {
                if (std::none_of(after.begin(), after.end(), [&](const Piece& p) { return same(p, old); })) {
                    draw_piece(old, old.from, old.to, mix(FADED, BASE, ease), 1 - ease * 1.6f, 0);
                }
            }
        }
        std::vector<Piece> arriving;
        for (auto piece : after) {
            const auto old = std::find_if(s.before.begin(), s.before.end(), [&](const Piece& p) { return same(p, piece); });
            if (old == s.before.end() && t < 1 && !s.fade_in) { arriving.push_back(piece); continue; }
            if (old != s.before.end()) piece.row = old->row + (piece.row - old->row) * ease;
            const float to = old == s.before.end() ? piece.to : old->to + (piece.to - old->to) * ease;
            Rgb color = mix(tone(piece, s.before_column), tone(piece, s.selected_column()), ease);
            if (s.fade_in) color = mix(BASE, tone(piece, s.selected_column()), ease);
            draw_piece(piece, piece.from, to, color, s.fade_in ? ease : 1, references(piece.block));
        }
        // Una copia nace encima del bloque original y se desliza a su versión.
        for (const auto& piece : arriving) {
            const size_t parent = s.column(static_cast<size_t>(piece.from)).parent;
            const auto& origins = s.column(parent - 1).rows;  // parent 0 no existe: columna vacía
            const bool has_origin = std::count(origins.begin(), origins.end(), static_cast<size_t>(piece.row)) > 0;
            const float origin = has_origin ? static_cast<float>(parent - 1) : piece.from;
            const float from = origin + (piece.from - origin) * ease;
            draw_piece(piece, from, from + piece.to - piece.from,
                       mix(has_origin ? SHARED : BASE, tone(piece, s.selected_column()), ease), ease, references(piece.block));
        }
    }
    size_t references(size_t block) const { return block == NO_BLOCK ? 0 : s.blocks()[block].ref_count; }

    void draw_piece(const Piece& piece, float from, float to, Rgb color, float ink, size_t refs) {
        const int top = y_of(piece.row);
        if (top < map_top || top + stride - 1 > map_bottom) return;
        const int x0 = static_cast<int>(std::lround(x_of(from)));
        const float end = x_of(to) - 1;  // Deja una columna de aire
        const int x1 = t < 1 ? static_cast<int>(std::floor(end)) : static_cast<int>(std::lround(end));
        if (x1 <= x0) return;
        const bool hovered = piece.block != NO_BLOCK && piece.block == shared.hover;
        if (hovered) color = mix(color, WHITE, 0.14f);

        const auto shade = [&](int x, int line) {
            // Reflejo suave: más claro arriba y a la izquierda.
            const float across = static_cast<float>(x - x0) / static_cast<float>(std::max(1, x1 - x0));
            Rgb c = mix(color, WHITE, 0.07f * (1 - across) + (line == 0 ? 0.03f : 0.f));
            const float at = (static_cast<float>(x) - x_of(0)) / column;
            if (shared.rollback_target && at >= static_cast<float>(shared.rollback_target)) c = mix(c, BASE, 0.72f);
            return c;
        };
        const int lines = std::max(1, stride - 1);
        // Sin espacio para separarlas, las filas alternan de tono.
        if (stride == 1 && std::lround(piece.row) % 2) color = mix(color, BASE, 0.16f);
        for (int line = 0; line < lines; ++line) {
            for (int x = std::max(x0, left); x < std::min(x1, left + width); ++x) {
                screen->CellAt(x, top + line).background_color = paint(shade(x, line));
                screen->CellAt(x, top + line).character = " ";
            }
            // Borde derecho con precisión de un octavo de celda mientras se mueve.
            static const char* const EIGHTHS[] = {"", "▏", "▎", "▍", "▌", "▋", "▊", "▉"};
            const int eighth = static_cast<int>((end - std::floor(end)) * 8);
            if (t < 1 && eighth > 0) put(x1, top + line, EIGHTHS[eighth], shade(x1, line));
        }
        for (int x = x0; stride > 1 && x < x1; ++x) put(x, top + lines, "▀", shade(x, lines));

        const int inner = x1 - x0 - 2;
        const std::string label = refs < 2 ? "" : inner >= 80 ? "in " + std::to_string(refs) + " versions" : "×" + std::to_string(refs);
        const int label_width = label.empty() ? 0 : static_cast<int>(glyphs(label).size()) + 1;
        const auto letters = glyphs(piece.text);
        // Si la pieza empieza fuera de la vista, su texto se lee desde el borde.
        const int start = std::max(x0, left) + 1;
        const Rgb ink_color = mix(color, INK, std::clamp(ink, 0.f, 1.f) * (color.r < 60 ? 0.55f : 0.95f));
        size_t next = 0;
        for (int line = 0; line < lines; ++line) {
            const int room = std::min(x1 - 1, left + width - 1) - start - (line == 0 ? label_width : 0);
            for (int i = 0; i < room && next < letters.size(); ++i, ++next) {
                const float at = (static_cast<float>(start + i) - x_of(0)) / column;
                const bool leaving = shared.rollback_target && at >= static_cast<float>(shared.rollback_target);
                put(start + i, top + line, letters[next], leaving ? mix(ink_color, BASE, 0.6f) : ink_color);
            }
        }
        if (!label.empty() && inner > label_width + 4) {
            const int at = std::min(x1, left + width) - label_width;
            const bool leaving = shared.rollback_target && (static_cast<float>(at) - x_of(0)) / column >= static_cast<float>(shared.rollback_target);
            text(at, top, label, mix(mix(color, INK, 0.6f * std::clamp(ink, 0.f, 1.f)), BASE, leaving ? 0.6f : 0.f));
        }
        if (piece.block != NO_BLOCK && t >= 1) {
            shared.hits.push_back({{x0, x1 - 1, top, top + stride - 1}, Hit::BLOCK, piece.block});
        }
    }

    void draw_headers() {
        const int y = header_top;
        if (s.columns() == 0) {
            text(left, map_top, s.has_file() ? "This file is empty. Press Enter to write in it." : "The disk is empty. Type /new and a name to create a file.", SOFT);
            return;
        }
        for (size_t c = 0; c < s.columns(); ++c) {
            const int x = static_cast<int>(std::lround(x_of(static_cast<float>(c))));
            if (x < left) continue;  // Columna cortada por el borde
            const int room = static_cast<int>(column) - 2;
            const bool draft = c == s.file().versions.size();
            const bool chosen = c == s.selected_column();
            Rgb color = chosen ? INK : SOFT;
            if (shared.rollback_target && c + 1 > shared.rollback_target) color = mix(color, BASE, 0.6f);
            const std::string title = draft ? "draft" : "v" + std::to_string(c + 1);
            const int end = text(x, y, title, color, chosen, room);
            const bool leaving = shared.rollback_target && c + 1 > shared.rollback_target;
            if (!draft && s.file().current == c + 1) text(end + 1, y, "current", mix(mix(COPIED, WHITE, 0.35f), BASE, leaving ? 0.6f : 0.f), false, room - static_cast<int>(title.size()) - 1);
            const size_t parent = s.column(c).parent;
            std::string note = parent == 0 ? (draft ? "not saved" : "first save") : std::to_string(s.copied_count(c)) + " changed";
            if (parent && parent != c) note += ", from v" + std::to_string(parent);
            text(x, y + 1, note, chosen ? SOFT : FAINT, false, room);
            if (!draft) shared.hits.insert(shared.hits.begin(), {{x - 1, x + static_cast<int>(column) - 2, y, map_bottom}, Hit::VERSION, c + 1});
        }
        if (shared.max_scroll > 0) {
            const std::string more = shared.scroll < shared.max_scroll ? "↓ more blocks below" : "↑ more blocks above";
            text(left, map_bottom + 1, more, FAINT);
        }
    }

    void draw_info(int y) {
        if (shared.hover != NO_BLOCK && shared.hover < s.blocks().size()) {
            const Block& block = s.blocks()[shared.hover];
            std::string line = "Block " + std::to_string(shared.hover) + ". ";
            if (!block.is_used) line += "Free";
            else if (block.ref_count == 0) line += "No version uses it, /gc will free it";
            else {
                line += "Used by";
                for (const auto& file : s.files) {
                    std::string versions;
                    for (const auto& v : file.versions) {
                        if (std::count(v.blocks.begin(), v.blocks.end(), shared.hover)) versions += " v" + std::to_string(v.version_number);
                    }
                    if (!versions.empty()) line += versions + " of " + file.name;
                }
            }
            text(left, y, line, INK, false, width);
            return;
        }
        if (s.columns() == 0) return;
        const size_t c = s.selected_column();
        const size_t copied = s.copied_count(c), reused = s.column(c).blocks.size() - copied;
        const bool draft = c == s.file().versions.size();
        const size_t parent = s.column(c).parent;
        // Una frase; el color de cada cifra es el de sus bloques en el mapa.
        int x = text(left, y, draft ? "Saving will write" : "Saving v" + std::to_string(c + 1) + " wrote", SOFT);
        x = swatch(x + 1, y, COPIED, plural(copied, "new block"));
        if (parent) {
            x = text(x, y, " and " + std::string(draft ? "reuse" : "reused"), SOFT);
            x = swatch(x + 1, y, SHARED, std::to_string(reused) + " from v" + std::to_string(parent));
        }
        if (!draft && x + 19 <= left + width) text(x + 3, y, s.file().versions[c].timestamp.substr(0, 16), FAINT);
    }
    int swatch(int x, int y, Rgb color, const std::string& label) {
        const int end = x + static_cast<int>(label.size()) + 2;
        for (int i = x; i < std::min(end, left + width); ++i) screen->CellAt(i, y).background_color = paint(color);
        text(x + 1, y, label, INK);
        return end;
    }

    void draw_disk(int per_line) {
        const auto& blocks = s.blocks();
        const auto used = std::count_if(blocks.begin(), blocks.end(), [](const Block& b) { return b.is_used; });
        int x = text(left, disk_top - 1, "Disk", INK, true);
        x = text(x + 2, disk_top - 1, std::to_string(used) + " of " + plural(blocks.size(), "block") + " used", SOFT);
        if (const size_t spared = s.saved_by_sharing()) x = text(x, disk_top - 1, ", " + std::to_string(spared) + " saved by sharing", SOFT);
        if (const size_t loose = s.orphans()) text(x + 2, disk_top - 1, std::to_string(loose) + " to clean up with /gc", mix(COPIED, WHITE, 0.35f));

        std::vector<bool> mine(blocks.size(), false);
        for (const auto& v : s.file().versions) {
            for (size_t b : v.blocks) mine[b] = true;
        }
        const auto position = [&](size_t i) {
            return std::make_pair(left + static_cast<int>(i) % per_line * 2, disk_top + static_cast<int>(i) / per_line);
        };
        size_t freed = 0;
        for (size_t i = 0; i < blocks.size(); ++i) {
            const auto [cx, cy] = position(i);
            if (cy > box_.y_max) break;
            Block block = blocks[i];
            const Block old = i < s.before_blocks.size() ? s.before_blocks[i] : block;
            // Los cambios llegan al disco cuando aterriza su ficha; la limpieza va por turnos.
            if (t < 1 && old.is_used && !block.is_used) {
                if (t < 0.15f + 0.05f * static_cast<float>(std::min<size_t>(freed++, 14))) block = old;
            } else if (t < 0.8f && (old.is_used != block.is_used || old.ref_count != block.ref_count)) {
                block = old;
            }
            shared.hits.push_back({{cx, cx + 1, cy, cy}, Hit::BLOCK, i});
            auto& cell = screen->CellAt(cx, cy);
            Rgb ground = BASE, ink = LINE;
            std::string glyph = "·";
            if (block.is_used && block.ref_count == 0) {
                ink = mix(COPIED, WHITE, 0.3f);
                ground = mix(BASE, COPIED, 0.22f);
                glyph = "0";
            } else if (block.is_used) {
                ground = mine[i] ? mix(FADED, WHITE, 0.05f) : mix(BASE, FADED, 0.7f);
                ink = mine[i] ? SOFT : FAINT;
                if (s.uses(s.selected_column(), i)) {
                    ground = s.copied_in(s.selected_column(), i) ? COPIED : SHARED;
                    ink = INK;
                }
                glyph = block.ref_count > 9 ? "+" : std::to_string(block.ref_count);
            }
            if (i == shared.hover) { ground = mix(ground, WHITE, 0.3f); ink = WHITE; }
            cell.background_color = paint(ground);
            put(cx, cy, glyph, ink);
        }
        if (t < 1) draw_chips(position);
    }

    // Fichas que van de la pieza a su lugar en el disco.
    template <typename Position>
    void draw_chips(const Position& position) {
        const float p = std::clamp((t - 0.2f) / 0.6f, 0.f, 1.f);
        if (p <= 0 || p >= 1) return;
        const float travel = p * p * (3 - 2 * p);
        const auto fly = [&](const Piece& piece, Rgb color) {
            const auto [tx, ty] = position(piece.block);
            const float sx = x_of(piece.from) + 1;
            const auto sy = static_cast<float>(std::clamp(y_of(piece.row), map_top, map_bottom));
            const int x = static_cast<int>(std::lround(sx + (static_cast<float>(tx) - sx) * travel));
            const int y = static_cast<int>(std::lround(sy + (static_cast<float>(ty) - sy) * travel));
            put(x, y, "█", color);
            put(x + 1, y, "█", color);
        };
        for (const auto& piece : s.pieces()) {
            if (piece.block != NO_BLOCK && !s.before_blocks[piece.block].ref_count) fly(piece, mix(COPIED, WHITE, 0.25f));
        }
        for (const auto& piece : s.before) {
            if (piece.block != NO_BLOCK && !s.blocks()[piece.block].ref_count) fly(piece, mix(FADED, WHITE, 0.3f));
        }
    }

    const Session& s;
    Shared& shared;
    ui::Screen* screen = nullptr;
    float t = 1, ease = 1, column = 0, scroll_x = 0;
    int left = 0, width = 0, map_top = 0, map_bottom = 0, disk_top = 0, stride = 2;
    int header_top = 0, info_line = 0, disk_lines = 0;
    int pane_from = 0, pane_to = 0;
};

// ------------------------------------------------------------------------ Logo

// KAIRON en píxeles de dos celdas. Cada uno es un bloque: cae en rosa, como un dato
// nuevo, y pasa a azul al quedar guardado. La I se queda como el único que cambió.
const std::vector<std::string> LOGO = {
    "#..#..##..I.###...##..#...#",
    "#.#..#..#.I.#..#.#..#.##..#",
    "##...####.I.###..#..#.#.#.#",
    "#.#..#..#.I.#.#..#..#.#..##",
    "#..#.#..#.I.#..#..##..#...#",
};

class Logo : public ui::Node {
public:
    explicit Logo(float seconds) : time(seconds) {}
    static constexpr float LENGTH = 1.5f;
    static constexpr int DROP = 4;  // Filas libres encima, para la caída

    void ComputeRequirement() override {
        requirement_.min_x = static_cast<int>(LOGO[0].size()) * 2;
        requirement_.min_y = static_cast<int>(LOGO.size()) + DROP;
    }
    void Render(ui::Screen& screen) override {
        constexpr Rgb stored{142, 149, 190};
        const Rgb fresh = mix(COPIED, WHITE, 0.12f);
        for (size_t row = 0; row < LOGO.size(); ++row) {
            for (size_t x = 0; x < LOGO[row].size(); ++x) {
                const char kind = LOGO[row][x];
                if (kind == '.') continue;
                // Caen de izquierda a derecha y de abajo arriba.
                const float delay = static_cast<float>(x) * 0.026f + static_cast<float>(LOGO.size() - row) * 0.035f;
                const float fall = std::clamp((time - delay) / 0.3f, 0.f, 1.f);
                if (fall <= 0) continue;
                const float settle = std::clamp((time - delay - 0.3f) / 0.3f, 0.f, 1.f);
                const float landed = 1 - std::pow(1 - fall, 3.f);
                Rgb color = kind == 'I' ? fresh : mix(fresh, stored, settle);
                color = mix(mix(color, WHITE, 0.10f), mix(color, BASE, 0.22f), static_cast<float>(row) / 4.f);
                color = mix(BASE, color, fall * 1.4f);
                const int y = box_.y_min + DROP + static_cast<int>(row) - static_cast<int>(std::lround((1 - landed) * static_cast<float>(DROP)));
                for (int side = 0; side < 2; ++side) {
                    screen.CellAt(box_.x_min + static_cast<int>(x) * 2 + side, y).background_color = paint(color);
                }
            }
        }
        if (time < LENGTH) ui::animation::RequestAnimationFrame();
    }

private:
    float time;
};

// ----------------------------------------------------------------- Aplicación

class Interface : public ui::ComponentBase {
public:
    Interface(Session& session, std::function<void()> quit, bool colors)
        : s(session), exit(std::move(quit)), true_color(colors) {
        ui::InputOption option;
        option.multiline = false;
        option.content = &line;
        option.cursor_position = &line_cursor;
        option.placeholder = "Type / to see what you can do, or /tour to learn how it works";
        option.transform = plain;
        option.on_change = [this] { choice = 0; };
        prompt = ui::Input(option);

        ui::InputOption text;
        text.content = &s.draft;
        text.cursor_position = &draft_cursor;
        text.transform = plain;
        text.on_change = [this] {
            s.update_draft();
            s.before_column = s.selected_column();
            s.before = s.pieces();
        };
        editor = ui::Input(text);
        Add(ui::Container::Tab({prompt, editor}, &focus));
        entry = s.is_new ? 1 : 0;  // Con un disco nuevo se propone el recorrido
    }

    ui::Element OnRender() override {
        using namespace ui;
        // FTXUI rebaja los colores cuando la terminal responde quién es.
        if (true_color) Terminal::SetColorSupport(Terminal::Color::TrueColor);
        focus = s.editing ? 1 : 0;
        shared.hits.clear();
        const auto size = Terminal::Size();
        const auto ink = [](Rgb c) { return color(paint(c)); };
        if (size.dimx < 60 || size.dimy < 22) {
            return vbox({filler(), paragraph("Make the window a little larger, at least 60 by 22.") | ink(SOFT) | hcenter, filler()}) | bgcolor(paint(BASE)) | flex;
        }
        if (welcome) return render_welcome(size.dimx);
        shared.rollback_target = preview_target();
        shared.focus = tour == VERSIONS ? Shared::VERSIONS
                       : tour == BLOCKS || tour == COLORS ? Shared::BLOCKS
                       : tour == DISK ? Shared::DISK
                                      : Shared::ALL;

        Elements tabs{text("  "), text("kairon") | bold | ink(INK), text("   ")};
        boxes.assign(s.files.size(), Box{});
        for (size_t i = 0; i < s.files.size(); ++i) {
            const bool open = i == s.active;
            tabs.push_back(text(" " + s.files[i].name + " ") | ink(open ? INK : FAINT) |
                           bgcolor(paint(open ? PANE : BASE)) | reflect(boxes[i]));
        }
        int tabs_width = 12;
        for (const auto& each : s.files) tabs_width += string_width(each.name) + 2;
        if (size.dimx >= tabs_width + 62) {  // La frase solo aparece si cabe con holgura
            tabs.push_back(filler());
            tabs.push_back(text("Every save is kept. Only what changed takes up space.  ") | ink(FAINT));
        }
        Element stage = std::make_shared<Stage>(s, shared);
        if (s.editing) {
            Element page = vbox({
                text(s.file().name) | ink(SOFT),
                text(""),
                editor->Render() | yframe | flex,
            });
            page = page | borderStyled(ROUNDED, paint(LINE));
            stage = size.dimx >= 100
                        ? hbox({text(" "), page | ui::size(WIDTH, EQUAL, size.dimx * 2 / 5), stage | flex})
                        : hbox({text(" "), page | flex, text(" ")});
        }

        Element body = stage | flex;
        const auto options = matches();
        if (!options.empty()) {
            Elements rows;
            for (size_t i = 0; i < options.size(); ++i) {
                const Command& c = *options[i];
                const bool on = i == choice;
                rows.push_back(hbox({
                    text(" /" + std::string(c.name) + " ") | ink(INK),
                    text(size.dimx < 70 ? "" : c.argument) | ink(FAINT) | flex,
                    text(c.help) | ink(on ? INK : SOFT),
                    text(" "),
                }) | bgcolor(paint(on ? mix(PANE, SHARED, 0.6f) : PANE)));
            }
            body = dbox({body, vbox({filler(), hbox({text(" "), vbox(rows) | clear_under | ui::size(WIDTH, EQUAL, std::min(size.dimx - 2, 66)), filler()})})}) | flex;
        }

        const bool past = s.selected && s.selected != s.file().current;
        const std::string hints = s.editing ? "Ctrl+S save    Esc discard"
                                  : past    ? "Enter edit from here    /use go back to v" + std::to_string(s.selected) + "    ← → versions"
                                            : "← → versions    Enter edit    Tab next file    Ctrl+C quit";
        Element foot = s.message.empty() ? text(hints) | ink(FAINT)
                                         : text(s.message) | ink(s.message_is_error ? mix(COPIED, WHITE, 0.4f) : INK);
        Elements page{text(""), hbox(tabs), text(""), body, text("")};
        if (tour) {
            page.push_back(hbox({text(" "), hbox({text(" "), paragraph(lesson()) | ink(INK) | flex | ui::size(HEIGHT, GREATER_THAN, 2), text("   "),
                                                 vbox({text(std::to_string(tour) + " of " + std::to_string(LAST)) | ink(FAINT)}), text(" ")}) |
                                                borderStyled(ROUNDED, paint(mix(COPIED, BASE, 0.25f))) | flex, text(" ")}));
            foot = text(s.message_is_error ? s.message
                        : s.editing ? "Ctrl+S save    Esc leave the tour"
                        : tour == TRY ? "Enter open the file    Esc leave the tour"
                        : tour == LAST ? "Enter finish"
                                       : "Enter next    Esc leave the tour") | ink(s.message_is_error ? mix(COPIED, WHITE, 0.4f) : SOFT);
        } else if (!s.editing) {
            page.push_back(hbox({text(" "), hbox({text("› ") | ink(SOFT), prompt->Render() | flex}) | borderStyled(ROUNDED, paint(LINE)) | flex, text(" ")}));
        }
        page.push_back(hbox({text("  "), foot}));
        return vbox(std::move(page)) | ink(INK) | bgcolor(paint(BASE));
    }

    bool OnEvent(ui::Event event) override {
        using ui::Event;
        if (event.is_mouse()) return on_mouse(event);
        if (event == Event::CtrlC) { exit(); return true; }
        if (welcome) return on_welcome(event);
        if (event.is_character() || event == Event::Return) s.message.clear();

        if (s.editing) {
            if (event == Event::Escape) { s.cancel_edit(); tour = OFF; return true; }
            if (event == Event::CtrlS) {
                const size_t count = s.file().versions.size();
                s.save_edit();
                shared.hover = NO_BLOCK;
                if (tour && !s.editing) tour = s.file().versions.size() > count ? DISK : TRY;
                return true;
            }
            return ComponentBase::OnEvent(event);
        }
        if (tour) {
            if (event == Event::ArrowLeft && s.selected > 1) s.select(s.selected - 1);
            if (event == Event::ArrowRight) s.select(s.selected + 1);
            if (event == Event::Escape) { tour = OFF; s.message.clear(); }
            if (event == Event::Return) {
                if (tour == TRY) { start_edit(); tour = EDIT; }
                else tour = tour == LAST ? OFF : static_cast<Step>(tour + 1);
                if (tour == TRY) s.select(s.file().current);
                s.message.clear();
            }
            return true;
        }
        const auto options = matches();
        if (line.empty()) {
            const size_t count = s.file().versions.size();
            if (event == Event::ArrowLeft) { if (s.selected > 1) s.select(s.selected - 1); return true; }
            if (event == Event::ArrowRight) { if (s.selected < count) s.select(s.selected + 1); return true; }
            if (event == Event::ArrowUp || event == Event::PageUp) { --shared.scroll; return true; }
            if (event == Event::ArrowDown || event == Event::PageDown) { ++shared.scroll; return true; }
            if (event == Event::Return) { start_edit(); return true; }
            if (event == Event::Tab && !s.files.empty()) { s.switch_file((s.active + 1) % s.files.size()); return true; }
            if (event == Event::TabReverse && !s.files.empty()) { s.switch_file((s.active + s.files.size() - 1) % s.files.size()); return true; }
        } else {
            if (event == Event::Escape) { set_line(""); return true; }
            if (!options.empty()) {
                if (event == Event::ArrowDown) { choice = (choice + 1) % options.size(); return true; }
                if (event == Event::ArrowUp) { choice = (choice + options.size() - 1) % options.size(); return true; }
                if (event == Event::Tab) { complete(*options[choice]); return true; }
            }
            if (event == Event::Return) {
                // Una orden que exige argumento se completa antes de ejecutarse.
                if (!options.empty() && options[choice]->argument[0] == '<') { complete(*options[choice]); return true; }
                submit(options.empty() ? line : options[choice]->name);
                return true;
            }
        }
        return ComponentBase::OnEvent(event);
    }

private:
    enum Step { OFF, VERSIONS, BLOCKS, COLORS, TRY, EDIT, DISK, LAST };

    // Una idea por paso, con las cifras del archivo que hay en pantalla.
    std::string lesson() const {
        const size_t count = s.file().versions.size();
        const std::string chosen = "v" + std::to_string(s.selected);
        switch (tour) {
            case VERSIONS:
                return s.file().name + " has been saved " + (count == 1 ? "once" : std::to_string(count) + " times") +
                       ". Each column is one of those versions, from the oldest to the newest.";
            case BLOCKS:
                return "The file is stored in small blocks, drawn as bars. A long bar is a single block shared by several versions, so it is stored only once.";
            case COLORS:
                return "Pink is what " + chosen + " had to write. Blue is what it reused. Press ← and → to compare versions.";
            case TRY:
                return s.message.empty() ? "Now try it yourself. Press Enter to open the file." : "Nothing changed. Press Enter and change a word this time.";
            case EDIT:
                return ui::Terminal::Size().dimx < 100 ? "Change any word, then press Ctrl+S to save a new version."
                                                       : "Change any word and watch the draft column. Pink blocks will be written, blue ones reused. Then press Ctrl+S.";
            case DISK:
                return "Saved as " + chosen + ". This is the disk. Each number is how many versions use that block, and only the pink ones are new.";
            case LAST:
                return "To go back in time, choose a version with ← and type /use. To delete the newer ones as well, type /rollback.";
            case OFF: break;
        }
        return "";
    }
    void start_tour() {
        if (!s.has_file()) { s.say("Create a file first: /new notes.txt", true); return; }
        s.select(s.file().current);
        tour = s.file().versions.empty() ? TRY : VERSIONS;
    }

    static ui::Element plain(ui::InputState state) {
        return state.element | ui::color(paint(state.is_placeholder ? FAINT : INK));
    }

    void set_line(const std::string& text) {
        line = text;
        line_cursor = static_cast<int>(line.size());
        choice = 0;
    }
    void complete(const Command& command) {
        std::string text = "/" + std::string(command.name);
        if (command.argument[0]) text += " ";
        if (std::string(command.name) == "delete") text += s.file().name;
        set_line(text);
    }
    void submit(const std::string& text) {
        set_line("");
        shared.hover = NO_BLOCK;
        if (text == "tour" || text == "/tour") { start_tour(); return; }
        if (!s.run(text)) exit();
        if (s.editing) draft_cursor = 0;
    }
    void start_edit() {
        s.edit();
        draft_cursor = 0;
    }

    // Órdenes que coinciden con lo escrito, mientras no haya argumentos.
    std::vector<const Command*> matches() const {
        std::vector<const Command*> out;
        if (s.editing || line.empty() || line[0] != '/' || line.find(' ') != std::string::npos) return out;
        for (const auto& command : COMMANDS) {
            if (std::string(command.name).rfind(line.substr(1), 0) == 0) out.push_back(&command);
        }
        return out;
    }
    size_t preview_target() const {
        const auto options = matches();
        if (!options.empty()) return std::string(options[choice]->name) == "rollback" ? s.selected : 0;
        const std::string start = "/rollback ";
        return line.rfind(start, 0) == 0 ? s.version_argument(line.substr(start.size())) : 0;
    }

    ui::Element render_welcome(int width) {
        using namespace ui;
        const auto ink = [](Rgb c) { return color(paint(c)); };
        const std::chrono::duration<float> shown = std::chrono::steady_clock::now() - opened;
        const std::vector<std::pair<std::string, std::string>> entries = {
            {"Open your files", "enter"}, {"Take the one minute tour", "t"}, {"Quit", "q"}};
        Elements menu;
        for (size_t i = 0; i < entries.size(); ++i) {
            const bool on = i == entry;
            menu.push_back(hbox({text("  " + entries[i].first) | ink(on ? INK : SOFT) | flex, text(on ? "enter" : i == 0 ? "" : entries[i].second) | ink(FAINT), text("  ")}) |
                           bgcolor(paint(on ? mix(PANE, SHARED, 0.6f) : BASE)) | ui::size(WIDTH, EQUAL, 40));
        }
        const auto used = std::count_if(s.blocks().begin(), s.blocks().end(), [](const Block& b) { return b.is_used; });
        return vbox({
                   filler(),
                   std::make_shared<Logo>(s.motion ? shown.count() : Logo::LENGTH) | hcenter,
                   text(""),
                   text("The file system that remembers every save") | ink(SOFT) | hcenter,
                   text(""),
                   text(""),
                   vbox(std::move(menu)) | hcenter,
                   filler(),
                   hbox({text("  " + s.path()) | ink(FAINT), filler(),
                         text(plural(s.files.size(), "file") + ", " + std::to_string(used) + " of " + plural(s.blocks().size(), "block") + " used  ") | ink(FAINT)}),
               }) | ui::size(WIDTH, EQUAL, width) | ui::color(paint(INK)) | bgcolor(paint(BASE)) | flex;
    }
    bool on_welcome(const ui::Event& event) {
        using ui::Event;
        if (event == Event::ArrowDown) entry = (entry + 1) % 3;
        else if (event == Event::ArrowUp) entry = (entry + 2) % 3;
        else if (event == Event::Return || event == Event::Escape || event == Event::t || event == Event::q) {
            const size_t chosen = event == Event::Return ? entry : event == Event::t ? 1 : event == Event::q ? 2 : 0;
            if (chosen == 2) { exit(); return true; }
            enter();
            if (chosen == 1) start_tour();
        } else if (event == Event::Character('/')) {
            enter();
            set_line("/");
        }
        return true;
    }
    void enter() {
        welcome = false;
        s.appear();
    }

    bool on_mouse(ui::Event& event) {
        const auto& mouse = event.mouse();
        if (welcome) return true;
        if (mouse.button == ui::Mouse::WheelUp || mouse.button == ui::Mouse::WheelDown) {
            if (s.editing) return ComponentBase::OnEvent(event);
            shared.scroll += mouse.button == ui::Mouse::WheelUp ? -1 : 1;
            return true;
        }
        size_t hover = NO_BLOCK;
        const bool click = mouse.button == ui::Mouse::Left && mouse.motion == ui::Mouse::Pressed;
        size_t version = 0;
        if (matches().empty()) {
            for (const auto& hit : shared.hits) {
                if (!hit.box.Contain(mouse.x, mouse.y)) continue;
                if (hit.kind == Hit::BLOCK) hover = hit.value;
                if (hit.kind == Hit::VERSION) version = hit.value;
            }
        }
        shared.hover = hover;
        if (click && !s.editing && !tour) {
            for (size_t i = 0; i < boxes.size(); ++i) {
                if (boxes[i].Contain(mouse.x, mouse.y)) s.switch_file(i);
            }
            if (version) s.select(version);
        }
        if (s.editing) ComponentBase::OnEvent(event);
        return true;
    }

    Session& s;
    std::function<void()> exit;
    bool true_color;
    Shared shared;
    std::vector<ui::Box> boxes;
    ui::Component prompt, editor;
    std::string line;
    int line_cursor = 0, draft_cursor = 0, focus = 0;
    size_t choice = 0;
    Step tour = OFF;
    bool welcome = true;
    size_t entry = 0;
    std::chrono::steady_clock::time_point opened = std::chrono::steady_clock::now();
};

// Windows Terminal a través de WSL no anuncia el color real que sí admite.
bool supports_true_color() {
    const char* term = std::getenv("TERM");
    const char* program = std::getenv("TERM_PROGRAM");
    return !(term && std::string(term) == "linux") && !(program && std::string(program) == "Apple_Terminal");
}

const char* const USAGE =
    "Usage: kairon [disk image] [--blocks N] [--block-size BYTES] [--no-motion]\n"
    "Defaults: kairon.img, 128 blocks of 64 bytes.\n"
    "An existing image must be opened with the sizes it was created with.\n";

size_t positive(const std::string& text, size_t max) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos) return 0;
    const size_t value = std::stoul(text);
    return value <= max ? value : 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string path = "kairon.img";
    size_t blocks = 128, block_size = 64;
    bool motion = true;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--help" || option == "-h") { std::cout << USAGE; return 0; }
        if (option == "--no-motion") motion = false;
        else if ((option == "--blocks" || option == "--block-size") && i + 1 < argc) {
            const size_t value = positive(argv[++i], option == "--blocks" ? 512 : 4096);
            if (value == 0) { std::cerr << option << " is out of range\n" << USAGE; return 2; }
            (option == "--blocks" ? blocks : block_size) = value;
        } else if (option[0] == '-') { std::cerr << USAGE; return 2; }
        else path = option;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        std::cerr << "kairon needs an interactive terminal\n";
        return 2;
    }
    try {
        Session session(path, blocks * block_size, block_size, motion);
        auto app = ui::App::Fullscreen();
        app.ForceHandleCtrlC(false);
        app.Loop(ui::Make<Interface>(session, app.ExitLoopClosure(), supports_true_color()));
    } catch (const std::exception& e) {
        std::cerr << "kairon: " << e.what() << std::endl;
        return 1;
    }
    return 0;
}
