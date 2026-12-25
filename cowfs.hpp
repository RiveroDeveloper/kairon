#ifndef COWFS_HPP
#define COWFS_HPP

#include <sys/types.h>  // ssize_t

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace cowfs {

constexpr size_t BLOCK_SIZE = 4096;          // Tamaño de bloque por defecto
constexpr size_t MAX_FILENAME_LENGTH = 255;
constexpr size_t MAX_FILES = 1024;
constexpr size_t NO_BLOCK = SIZE_MAX;        // "Sin bloque": el índice 0 es un bloque válido

using fd_t = int32_t;

enum class FileMode {
    READ = 0x01,
    WRITE = 0x02,
    CREATE = 0x04   // Escritura; crea el archivo si no existe
};

struct FileStatus {
    bool is_open;
    bool is_modified;        // Este descriptor ha cambiado el archivo
    size_t current_size;
    size_t current_version;
};

// Estado de un bloque del disco.
//   is_used && ref_count > 0   lo usan ref_count versiones
//   is_used && ref_count == 0  huérfano: ocupa espacio hasta garbage_collect()
//   !is_used                   libre
struct Block {
    bool is_used = false;
    size_t ref_count = 0;
};

struct VersionInfo {
    size_t version_number = 0;
    size_t block_index = NO_BLOCK;   // Primer bloque, o NO_BLOCK si está vacía
    size_t size = 0;
    std::string timestamp;
    size_t delta_start = 0;          // Byte donde comienzan los cambios
    size_t delta_size = 0;           // Bytes nuevos respecto a prev_version
    size_t prev_version = 0;         // Versión de la que parte (0 = ninguna)
    std::vector<size_t> blocks;      // Mapa de bloques, en orden de lectura
    std::vector<size_t> lengths;     // Bytes que se usan de cada bloque (1..tamaño)
};

struct Inode {
    std::string filename;
    bool is_used = false;
    size_t current_version = 0;      // 0 = todavía sin contenido
    std::vector<VersionInfo> version_history;
};

class COWFileSystem {
public:
    // Abre la imagen de disk_path, o la crea si no existe. Lanza
    // std::invalid_argument si el tamaño no es válido y std::runtime_error si
    // la imagen no se puede leer, está dañada o tiene otra geometría.
    COWFileSystem(const std::string& disk_path, size_t disk_size,
                  size_t block_size = BLOCK_SIZE);
    ~COWFileSystem();

    COWFileSystem(const COWFileSystem&) = delete;
    COWFileSystem& operator=(const COWFileSystem&) = delete;

    fd_t create(const std::string& filename);
    fd_t open(const std::string& filename, FileMode mode);
    ssize_t read(fd_t fd, void* buffer, size_t size);
    // Reemplaza el contenido completo y crea una versión nueva.
    ssize_t write(fd_t fd, const void* buffer, size_t size);
    // Mapa que resultaría de escribir sobre la versión base, sin escribir nada:
    // los bloques que habría que copiar salen como NO_BLOCK.
    VersionInfo preview_write(fd_t fd, size_t base, const void* buffer, size_t size) const;
    int close(fd_t fd);
    // Elimina el archivo y su historial. Falla si está abierto.
    bool remove(const std::string& filename);

    size_t get_version_count(fd_t fd) const;
    std::vector<VersionInfo> get_version_history(fd_t fd) const;
    // Lee una versión cualquiera sin cambiar la actual.
    bool read_version(fd_t fd, size_t version, std::vector<uint8_t>& data) const;
    // Cambia la versión actual sin borrar ninguna.
    bool revert_to_version(fd_t fd, size_t version);
    // Vuelve a una versión y borra todas las posteriores.
    bool rollback_to_version(fd_t fd, size_t version_number);

    bool list_files(std::vector<std::string>& files) const;
    size_t get_file_size(fd_t fd) const;
    FileStatus get_file_status(fd_t fd) const;

    size_t get_total_memory_usage() const;
    void garbage_collect();
    // Guarda la imagen en disco. El destructor también lo hace.
    bool sync();

    size_t get_block_size() const { return block_size; }
    const std::vector<Block>& get_blocks() const { return blocks; }

private:
    struct FileDescriptor {
        size_t inode = 0;
        FileMode mode = FileMode::READ;
        size_t current_position = 0;
        bool is_valid = false;
        bool is_modified = false;
    };

    bool valid_fd(fd_t fd) const;
    bool writable_fd(fd_t fd) const;
    Inode* find_inode(const std::string& filename);
    const VersionInfo* find_version(const Inode& inode, size_t version) const;
    const VersionInfo* current_version(const Inode& inode) const;
    fd_t allocate_file_descriptor(size_t inode, FileMode mode);

    uint8_t* block_data(size_t index) { return data.data() + index * block_size; }
    const uint8_t* block_data(size_t index) const { return data.data() + index * block_size; }
    void copy_out(const VersionInfo& version, size_t offset, uint8_t* out, size_t size) const;

    // Bloques libres como tramos contiguos: inicio -> cantidad
    bool allocate_blocks(size_t count, std::vector<size_t>& out);
    void add_to_free_list(size_t start, size_t count);
    std::map<size_t, size_t>::iterator find_best_fit(size_t blocks_needed);

    void increment_block_refs(const std::vector<size_t>& indices);
    void decrement_block_refs(const std::vector<size_t>& indices);

    void share_blocks(const VersionInfo* base, const uint8_t* bytes, size_t size, VersionInfo& out) const;
    static void find_delta(const uint8_t* old_data, size_t old_size,
                           const uint8_t* new_data, size_t new_size,
                           size_t& delta_start, size_t& delta_size);

    void load(const std::string& image);
    std::string serialize() const;

    std::string disk_path;
    size_t block_size;
    std::vector<FileDescriptor> file_descriptors;
    std::vector<Inode> inodes;
    std::vector<Block> blocks;
    std::vector<uint8_t> data;
    std::map<size_t, size_t> free_blocks;
};

}  // namespace cowfs

#endif  // COWFS_HPP
