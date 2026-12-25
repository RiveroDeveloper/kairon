#include "cowfs.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace cowfs {

namespace {

const std::string MAGIC = "COWFS003";

std::string get_current_timestamp() {
    const std::time_t now = std::time(nullptr);
    char text[32];
    const size_t length = std::strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    return std::string(text, length);
}

bool valid_filename(const std::string& name) {
    return !name.empty() && name.size() <= MAX_FILENAME_LENGTH &&
           name.find('\0') == std::string::npos;
}

uint64_t checksum(const char* bytes, size_t size) {  // FNV-1a
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ static_cast<uint8_t>(bytes[i])) * 1099511628211ULL;
    }
    return hash;
}

void put_number(std::string& out, uint64_t value) {  // Little-endian, 8 bytes
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
}

void put_text(std::string& out, const std::string& text) {
    put_number(out, text.size());
    out += text;
}

// Lector que nunca pasa del final de la imagen.
class Reader {
public:
    Reader(const char* start, size_t size) : bytes(start), left(size) {}

    const char* take(size_t size) {
        if (size > left) throw std::runtime_error("Disk image is truncated");
        const char* start = bytes;
        bytes += size;
        left -= size;
        return start;
    }
    size_t number() {
        const char* raw = take(8);
        uint64_t value = 0;
        for (int i = 0; i < 8; ++i) value |= static_cast<uint64_t>(static_cast<uint8_t>(raw[i])) << (8 * i);
        return static_cast<size_t>(value);
    }
    std::string text(size_t max) {
        const size_t size = number();
        require(size <= max);
        return std::string(take(size), size);
    }
    static void require(bool condition) {
        if (!condition) throw std::runtime_error("Disk image is corrupt");
    }
    bool done() const { return left == 0; }

private:
    const char* bytes;
    size_t left;
};

}  // namespace

COWFileSystem::COWFileSystem(const std::string& path, size_t disk_size, size_t bytes_per_block)
    : disk_path(path), block_size(bytes_per_block) {
    if (block_size == 0 || disk_size < block_size) {
        throw std::invalid_argument("The disk must hold at least one block");
    }
    const size_t total_blocks = disk_size / block_size;
    file_descriptors.resize(MAX_FILES);
    inodes.resize(MAX_FILES);
    blocks.resize(total_blocks);
    data.resize(total_blocks * block_size);

    std::error_code error;
    if (std::filesystem::exists(disk_path, error) &&
        !(std::filesystem::is_regular_file(disk_path, error) &&
          std::filesystem::file_size(disk_path, error) == 0)) {
        std::ifstream disk(disk_path, std::ios::binary);
        if (!disk) throw std::runtime_error("Cannot open disk image " + disk_path);
        const std::string image((std::istreambuf_iterator<char>(disk)), std::istreambuf_iterator<char>());
        if (disk.bad()) throw std::runtime_error("Cannot read disk image " + disk_path);
        load(image);
    } else {
        add_to_free_list(0, total_blocks);
        if (!sync()) throw std::runtime_error("Failed to initialize disk");
    }
}

COWFileSystem::~COWFileSystem() {
    try {
        sync();
    } catch (const std::exception& e) {
        std::cerr << "Error: could not save the disk image: " << e.what() << std::endl;
    }
}

// ---------------------------------------------------------------- Persistencia

std::string COWFileSystem::serialize() const {
    std::string out = MAGIC;
    put_number(out, block_size);
    put_number(out, blocks.size());
    put_number(out, std::count_if(inodes.begin(), inodes.end(), [](const Inode& i) { return i.is_used; }));
    for (const auto& inode : inodes) {
        if (!inode.is_used) continue;
        put_text(out, inode.filename);
        put_number(out, inode.current_version);
        put_number(out, inode.version_history.size());
        for (const auto& v : inode.version_history) {
            put_number(out, v.size);
            put_text(out, v.timestamp);
            put_number(out, v.delta_start);
            put_number(out, v.delta_size);
            put_number(out, v.prev_version);
            put_number(out, v.blocks.size());
            for (size_t i = 0; i < v.blocks.size(); ++i) {
                put_number(out, v.blocks[i]);
                put_number(out, v.lengths[i]);
            }
        }
    }
    // Solo se guardan los bloques con contenido vivo, en orden de índice.
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].ref_count > 0) out.append(reinterpret_cast<const char*>(block_data(i)), block_size);
    }
    put_number(out, checksum(out.data(), out.size()));
    return out;
}

void COWFileSystem::load(const std::string& image) {
    if (image.size() < MAGIC.size() + 8 || image.compare(0, MAGIC.size(), MAGIC) != 0) {
        throw std::runtime_error("Not a Kairon disk image: " + disk_path);
    }
    const size_t body = image.size() - 8;
    Reader tail(image.data() + body, 8);
    Reader::require(tail.number() == checksum(image.data(), body));

    Reader in(image.data() + MAGIC.size(), body - MAGIC.size());
    if (in.number() != block_size || in.number() != blocks.size()) {
        throw std::runtime_error("Disk image was created with a different size: " + disk_path);
    }
    const size_t file_count = in.number();
    Reader::require(file_count <= MAX_FILES);
    for (size_t f = 0; f < file_count; ++f) {
        const std::string filename = in.text(MAX_FILENAME_LENGTH);
        Reader::require(valid_filename(filename) && !find_inode(filename));
        Inode& inode = inodes[f];
        inode.filename = filename;
        inode.current_version = in.number();
        const size_t versions = in.number();
        Reader::require(inode.current_version <= versions && (inode.current_version == 0) == (versions == 0));
        for (size_t n = 1; n <= versions; ++n) {
            VersionInfo v;
            v.version_number = n;
            v.size = in.number();
            Reader::require(v.size <= data.size());
            v.timestamp = in.text(64);
            v.delta_start = in.number();
            v.delta_size = in.number();
            v.prev_version = in.number();
            Reader::require(v.prev_version < n && v.delta_start <= v.size &&
                            v.delta_size <= v.size - v.delta_start);
            const size_t count = in.number();
            size_t left = v.size;
            for (size_t i = 0; i < count; ++i) {
                const size_t index = in.number();
                const size_t length = in.number();
                Reader::require(index < blocks.size() && length > 0 && length <= std::min(block_size, left));
                v.blocks.push_back(index);
                v.lengths.push_back(length);
                left -= length;
            }
            Reader::require(left == 0);
            if (count > 0) v.block_index = v.blocks.front();
            // Los contadores se recalculan: así nunca contradicen al historial.
            increment_block_refs(v.blocks);
            inode.version_history.push_back(std::move(v));
        }
        inode.is_used = true;
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].ref_count > 0) {
            blocks[i].is_used = true;
            std::memcpy(block_data(i), in.take(block_size), block_size);
        } else {
            add_to_free_list(i, 1);
        }
    }
    Reader::require(in.done());
}

bool COWFileSystem::sync() {
    // Se escribe aparte y se renombra: un fallo a medias no daña la imagen anterior.
    const std::string temporary = disk_path + ".tmp";
    const std::string image = serialize();
    std::error_code error;
    {
        std::ofstream disk(temporary, std::ios::binary | std::ios::trunc);
        disk.write(image.data(), static_cast<std::streamsize>(image.size()));
        disk.close();
        if (!disk) {
            std::cerr << "Error: cannot write " << temporary << std::endl;
            std::filesystem::remove(temporary, error);
            return false;
        }
    }
    std::filesystem::rename(temporary, disk_path, error);
    if (error) {
        std::cerr << "Error: cannot replace " << disk_path << ": " << error.message() << std::endl;
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }
    return true;
}

// -------------------------------------------------------------------- Archivos

fd_t COWFileSystem::create(const std::string& filename) {
    if (!valid_filename(filename)) {
        std::cerr << "Error: Invalid filename" << std::endl;
        return -1;
    }
    if (find_inode(filename)) {
        std::cerr << "Error: File already exists" << std::endl;
        return -1;
    }
    const auto free_inode = std::find_if(inodes.begin(), inodes.end(), [](const Inode& i) { return !i.is_used; });
    if (free_inode == inodes.end()) {
        std::cerr << "Error: No free inodes available" << std::endl;
        return -1;
    }
    const fd_t fd = allocate_file_descriptor(static_cast<size_t>(free_inode - inodes.begin()), FileMode::WRITE);
    if (fd < 0) return -1;

    *free_inode = Inode{};
    free_inode->filename = filename;
    free_inode->is_used = true;
    return fd;
}

fd_t COWFileSystem::open(const std::string& filename, FileMode mode) {
    const Inode* inode = find_inode(filename);
    if (!inode) {
        if (mode == FileMode::CREATE) return create(filename);
        std::cerr << "File not found: " << filename << std::endl;
        return -1;
    }
    return allocate_file_descriptor(static_cast<size_t>(inode - inodes.data()), mode);
}

int COWFileSystem::close(fd_t fd) {
    if (!valid_fd(fd)) return -1;
    file_descriptors[fd] = FileDescriptor{};
    return 0;
}

bool COWFileSystem::remove(const std::string& filename) {
    Inode* inode = find_inode(filename);
    if (!inode) return false;
    const size_t index = static_cast<size_t>(inode - inodes.data());
    for (const auto& fd : file_descriptors) {
        if (fd.is_valid && fd.inode == index) {
            std::cerr << "Error: File is open" << std::endl;
            return false;
        }
    }
    for (const auto& version : inode->version_history) decrement_block_refs(version.blocks);
    *inode = Inode{};
    return true;
}

ssize_t COWFileSystem::read(fd_t fd, void* buffer, size_t size) {
    if (!valid_fd(fd) || (!buffer && size > 0)) {
        std::cerr << "Invalid file descriptor or buffer in read" << std::endl;
        return -1;
    }
    auto& entry = file_descriptors[fd];
    const VersionInfo* version = current_version(inodes[entry.inode]);
    // Otro descriptor puede haber acortado el archivo: la posición puede sobrar.
    if (!version || entry.current_position >= version->size) return 0;

    const size_t count = std::min(size, version->size - entry.current_position);
    copy_out(*version, entry.current_position, static_cast<uint8_t*>(buffer), count);
    entry.current_position += count;
    return static_cast<ssize_t>(count);
}

ssize_t COWFileSystem::write(fd_t fd, const void* buffer, size_t size) {
    if (!writable_fd(fd) || (!buffer && size > 0)) {
        std::cerr << "File not opened for writing, or invalid buffer" << std::endl;
        return -1;
    }
    if (size > data.size()) {
        std::cerr << "Error: The content is larger than the disk" << std::endl;
        return -1;
    }
    auto& entry = file_descriptors[fd];
    Inode& inode = inodes[entry.inode];
    const uint8_t* bytes = static_cast<const uint8_t*>(buffer);
    const VersionInfo* previous = current_version(inode);

    std::vector<uint8_t> old_data;
    if (previous) {
        old_data.resize(previous->size);
        copy_out(*previous, 0, old_data.data(), old_data.size());
    }
    if (old_data.size() == size && (previous || size == 0) &&
        (size == 0 || std::memcmp(old_data.data(), bytes, size) == 0)) {
        entry.current_position = size;  // Nada cambió: no hay versión nueva
        return static_cast<ssize_t>(size);
    }

    VersionInfo version;
    version.version_number = inode.version_history.size() + 1;
    version.prev_version = inode.current_version;
    version.size = size;
    version.timestamp = get_current_timestamp();
    find_delta(old_data.data(), old_data.size(), bytes, size, version.delta_start, version.delta_size);

    share_blocks(previous, bytes, size, version);
    const auto copies = static_cast<size_t>(std::count(version.blocks.begin(), version.blocks.end(), NO_BLOCK));

    // Se reserva todo antes de tocar el archivo: si no cabe, no queda nada a medias.
    std::vector<size_t> fresh;
    inode.version_history.reserve(inode.version_history.size() + 1);
    if (!allocate_blocks(copies, fresh)) {
        std::cerr << "Error: No space left on disk" << std::endl;
        return -1;
    }
    size_t offset = 0, next = 0;
    for (size_t i = 0; i < version.blocks.size(); ++i) {
        const size_t used = version.lengths[i];
        if (version.blocks[i] == NO_BLOCK) {
            uint8_t* target = block_data(fresh[next]);
            std::memcpy(target, bytes + offset, used);
            std::fill_n(target + used, block_size - used, uint8_t{0});
            version.blocks[i] = fresh[next++];
        }
        offset += used;
    }
    if (!version.blocks.empty()) version.block_index = version.blocks.front();

    increment_block_refs(version.blocks);
    inode.current_version = version.version_number;
    inode.version_history.push_back(std::move(version));
    entry.current_position = size;
    entry.is_modified = true;
    return static_cast<ssize_t>(size);
}

VersionInfo COWFileSystem::preview_write(fd_t fd, size_t base, const void* buffer, size_t size) const {
    VersionInfo version;
    if (!valid_fd(fd) || (!buffer && size > 0)) return version;
    version.size = size;
    version.prev_version = base;
    share_blocks(find_version(inodes[file_descriptors[fd].inode], base),
                 static_cast<const uint8_t*>(buffer), size, version);
    return version;
}

// Decide qué bloques de la versión base sirven para el contenido nuevo. Un bloque
// se reutiliza si sus bytes siguen a la misma distancia del principio o del final:
// así, insertar o borrar en medio no obliga a copiar lo que viene después.
void COWFileSystem::share_blocks(const VersionInfo* base, const uint8_t* bytes, size_t size, VersionInfo& out) const {
    struct Match {
        size_t position, length, block;
    };
    std::vector<Match> matches;
    if (base) {
        size_t old_position = 0, end = 0;
        for (size_t i = 0; i < base->blocks.size(); ++i) {
            const size_t length = base->lengths[i];
            const auto fits = [&](size_t position) {
                return position >= end && position <= size && length <= size - position &&
                       std::memcmp(block_data(base->blocks[i]), bytes + position, length) == 0;
            };
            const size_t to_end = base->size - old_position;
            const bool from_start = fits(old_position);
            if (from_start || (to_end <= size && fits(size - to_end))) {
                const size_t position = from_start ? old_position : size - to_end;
                matches.push_back({position, length, base->blocks[i]});
                end = position + length;
            }
            old_position += length;
        }
    }
    out.blocks.clear();
    out.lengths.clear();
    size_t position = 0;
    const auto copy_until = [&](size_t end) {
        while (position < end) {
            const size_t length = std::min(block_size, end - position);
            out.blocks.push_back(NO_BLOCK);
            out.lengths.push_back(length);
            position += length;
        }
    };
    for (size_t i = 0; i < matches.size(); ++i) {
        const Match& match = matches[i];
        // Un trozo vecino que cabe en el bloque que de todos modos se va a copiar se
        // une a él; si no, cada edición dejaría fragmentos cada vez más pequeños.
        const size_t gap = match.position - position;
        const size_t tail = gap % block_size;
        if (tail > 0 && tail + match.length <= block_size) continue;
        const size_t next = i + 1 < matches.size() ? matches[i + 1].position : size;
        const size_t after = (next - match.position - match.length) % block_size;
        if (after > 0 && after + match.length <= block_size) continue;
        copy_until(match.position);
        out.blocks.push_back(match.block);
        out.lengths.push_back(match.length);
        position += match.length;
    }
    copy_until(size);
}

// ------------------------------------------------------------------- Versiones

size_t COWFileSystem::get_version_count(fd_t fd) const {
    return valid_fd(fd) ? inodes[file_descriptors[fd].inode].version_history.size() : 0;
}

std::vector<VersionInfo> COWFileSystem::get_version_history(fd_t fd) const {
    if (!valid_fd(fd)) {
        std::cerr << "get_version_history: Invalid file descriptor: " << fd << std::endl;
        return {};
    }
    return inodes[file_descriptors[fd].inode].version_history;
}

bool COWFileSystem::read_version(fd_t fd, size_t version, std::vector<uint8_t>& out) const {
    if (!valid_fd(fd)) return false;
    const VersionInfo* info = find_version(inodes[file_descriptors[fd].inode], version);
    if (!info) return false;
    out.resize(info->size);
    copy_out(*info, 0, out.data(), out.size());
    return true;
}

bool COWFileSystem::revert_to_version(fd_t fd, size_t version) {
    if (!writable_fd(fd)) {
        std::cerr << "Error: File not opened for writing" << std::endl;
        return false;
    }
    auto& entry = file_descriptors[fd];
    Inode& inode = inodes[entry.inode];
    if (!find_version(inode, version)) {
        std::cerr << "Error: Version " << version << " does not exist" << std::endl;
        return false;
    }
    if (inode.current_version != version) entry.is_modified = true;
    inode.current_version = version;
    entry.current_position = 0;
    return true;
}

bool COWFileSystem::rollback_to_version(fd_t fd, size_t version_number) {
    const size_t before = get_version_count(fd);
    if (!revert_to_version(fd, version_number)) return false;

    auto& entry = file_descriptors[fd];
    auto& history = inodes[entry.inode].version_history;
    // Los números son consecutivos y ninguna versión parte de una posterior.
    for (size_t i = version_number; i < history.size(); ++i) decrement_block_refs(history[i].blocks);
    history.resize(version_number);
    if (before != version_number) entry.is_modified = true;
    return true;
}

// ---------------------------------------------------------------------- Estado

bool COWFileSystem::list_files(std::vector<std::string>& files) const {
    files.clear();
    for (const auto& inode : inodes) {
        if (inode.is_used) files.push_back(inode.filename);
    }
    return true;
}

size_t COWFileSystem::get_file_size(fd_t fd) const {
    return get_file_status(fd).current_size;
}

FileStatus COWFileSystem::get_file_status(fd_t fd) const {
    if (!valid_fd(fd)) return {false, false, 0, 0};
    const auto& entry = file_descriptors[fd];
    const Inode& inode = inodes[entry.inode];
    const VersionInfo* version = current_version(inode);
    return {true, entry.is_modified, version ? version->size : 0, inode.current_version};
}

size_t COWFileSystem::get_total_memory_usage() const {
    return block_size * static_cast<size_t>(std::count_if(blocks.begin(), blocks.end(),
                                                          [](const Block& b) { return b.is_used; }));
}

// --------------------------------------------------------------------- Bloques

void COWFileSystem::garbage_collect() {
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].is_used && blocks[i].ref_count == 0) {
            blocks[i].is_used = false;
            std::fill_n(block_data(i), block_size, uint8_t{0});
            add_to_free_list(i, 1);
        }
    }
}

bool COWFileSystem::allocate_blocks(size_t count, std::vector<size_t>& out) {
    const auto available = [&] {
        size_t total = 0;
        for (const auto& run : free_blocks) total += run.second;
        return total;
    };
    if (available() < count) garbage_collect();
    if (available() < count) return false;

    out.reserve(count);
    while (out.size() < count) {
        const auto run = find_best_fit(count - out.size());
        const size_t start = run->first;
        const size_t length = run->second;
        const size_t taken = std::min(length, count - out.size());
        free_blocks.erase(run);
        if (taken < length) free_blocks.emplace(start + taken, length - taken);
        for (size_t i = start; i < start + taken; ++i) {
            blocks[i].is_used = true;
            blocks[i].ref_count = 0;
            out.push_back(i);
        }
    }
    return true;
}

// El tramo más pequeño donde cabe todo; si ninguno alcanza, el más grande.
std::map<size_t, size_t>::iterator COWFileSystem::find_best_fit(size_t blocks_needed) {
    auto best = free_blocks.begin();
    for (auto run = free_blocks.begin(); run != free_blocks.end(); ++run) {
        const bool fits = run->second >= blocks_needed;
        const bool best_fits = best->second >= blocks_needed;
        if (fits ? (!best_fits || run->second < best->second)
                 : (!best_fits && run->second > best->second)) {
            best = run;
        }
    }
    return best;
}

void COWFileSystem::add_to_free_list(size_t start, size_t count) {
    auto run = free_blocks.emplace(start, count).first;
    const auto next = std::next(run);
    if (next != free_blocks.end() && start + count == next->first) {
        run->second += next->second;
        free_blocks.erase(next);
    }
    if (run != free_blocks.begin()) {
        const auto previous = std::prev(run);
        if (previous->first + previous->second == start) {
            previous->second += run->second;
            free_blocks.erase(run);
        }
    }
}

void COWFileSystem::increment_block_refs(const std::vector<size_t>& indices) {
    for (size_t index : indices) ++blocks[index].ref_count;
}

void COWFileSystem::decrement_block_refs(const std::vector<size_t>& indices) {
    for (size_t index : indices) --blocks[index].ref_count;
}

// ------------------------------------------------------------------ Auxiliares

bool COWFileSystem::valid_fd(fd_t fd) const {
    return fd >= 0 && static_cast<size_t>(fd) < file_descriptors.size() && file_descriptors[fd].is_valid;
}

bool COWFileSystem::writable_fd(fd_t fd) const {
    return valid_fd(fd) && file_descriptors[fd].mode != FileMode::READ;
}

Inode* COWFileSystem::find_inode(const std::string& filename) {
    for (auto& inode : inodes) {
        if (inode.is_used && inode.filename == filename) return &inode;
    }
    return nullptr;
}

const VersionInfo* COWFileSystem::find_version(const Inode& inode, size_t version) const {
    return version >= 1 && version <= inode.version_history.size() ? &inode.version_history[version - 1]
                                                                    : nullptr;
}

const VersionInfo* COWFileSystem::current_version(const Inode& inode) const {
    return find_version(inode, inode.current_version);
}

fd_t COWFileSystem::allocate_file_descriptor(size_t inode, FileMode mode) {
    for (size_t i = 0; i < file_descriptors.size(); ++i) {
        if (file_descriptors[i].is_valid) continue;
        file_descriptors[i] = {inode, mode, 0, true, false};
        return static_cast<fd_t>(i);
    }
    std::cerr << "Error: No free file descriptors" << std::endl;
    return -1;
}

void COWFileSystem::copy_out(const VersionInfo& version, size_t offset, uint8_t* out, size_t size) const {
    for (size_t i = 0; size > 0; ++i) {
        const size_t length = version.lengths[i];
        if (offset >= length) {
            offset -= length;
            continue;
        }
        const size_t chunk = std::min(size, length - offset);
        std::memcpy(out, block_data(version.blocks[i]) + offset, chunk);
        out += chunk;
        size -= chunk;
        offset = 0;
    }
}

// Tramo de new_data que difiere, quitando el principio y el final comunes.
// delta_size es 0 cuando solo se borró contenido.
void COWFileSystem::find_delta(const uint8_t* old_data, size_t old_size,
                               const uint8_t* new_data, size_t new_size,
                               size_t& delta_start, size_t& delta_size) {
    const size_t shortest = std::min(old_size, new_size);
    delta_start = 0;
    while (delta_start < shortest && old_data[delta_start] == new_data[delta_start]) ++delta_start;
    size_t suffix = 0;
    while (suffix < shortest - delta_start &&
           old_data[old_size - 1 - suffix] == new_data[new_size - 1 - suffix]) {
        ++suffix;
    }
    delta_size = new_size - delta_start - suffix;
}

}  // namespace cowfs
