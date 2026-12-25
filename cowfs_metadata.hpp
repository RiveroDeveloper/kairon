#ifndef COWFS_METADATA_HPP
#define COWFS_METADATA_HPP

#include "cowfs.hpp"
#include <string>

namespace cowfs {

class MetadataManager {
public:
    static bool save_and_print_metadata(COWFileSystem& fs, const std::string& version_label);
    static void print_metadata(COWFileSystem& fs);
    static bool save_metadata(COWFileSystem& fs, const std::string& version_label);

    // Estado completo: archivos, versiones, mapas de bloques y contadores.
    static std::string generate_metadata_json(COWFileSystem& fs);
    // Escapa un texto para usarlo dentro de una cadena JSON.
    static std::string escape_json(const std::string& text);
};

}  // namespace cowfs

#endif  // COWFS_METADATA_HPP
