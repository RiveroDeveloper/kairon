![Kairon welcome screen in the terminal](docs/welcome.png)

Kairon keeps every version of your files without saving again what did not change. Change one word and only the piece that contains it is saved again. You can go back to any earlier version, and the terminal shows what is stored at each step.

It is a small file system written in C++17 to show how copy-on-write works. It runs inside its own simulated disk, a single file called `kairon.img`, and **does not open or change the other files on your computer**.

**New here?** [Run it](#run-it) and choose "Take the one minute tour". You will change a sample file and see what gets saved. Type `/tour` at any time to repeat it.

## What You See

Files are split into small pieces called blocks. Each column is a version of the file and each bar is a block:

```
 v1                  v2                  v3                  v4 current
 first save          1 changed           1 changed           2 changed

 [ Harbor log for December, kept by the night watch at north pier.        x4 ]
 [ Low tide at 06:40 under a clear sky, with no wind      x3 ] [ Low tide at  ]
 [ Two fishing boats left before sunrise and sailed to the island.        x4 ]
 [ The pier light is ] [ The pier light works again after the repair      x3 ]
```

A long bar is one block shared by several versions, so it is stored only once. The number on the right is how many versions use it. In the terminal, pink blocks are the ones the selected version had to save, and blue ones are reused from the version it came from.

## Run It

It needs Linux or WSL on x86-64, `make`, `curl` and a C++17 compiler. The terminal interface uses [FTXUI](https://github.com/ArthurSonzogni/FTXUI) (MIT). `make` downloads the prebuilt 0.7 MB release into `build/` and checks its SHA-256. The library itself has no dependencies.

```sh
git clone https://github.com/RiveroDeveloper/kairon.git
cd kairon
make run
```

On Windows, run the last step from PowerShell as `wsl make run`.

The disk is saved in `kairon.img`. Use `make run DISK=other.img` for a different one, or `build/kairon --help` for the number and size of blocks. A new disk starts with two sample files.

### Try It

1. Choose "Open your files", type `/new notes.txt` and press `Enter`.
2. Write a few lines and press `Ctrl+S`. That is version 1.
3. Press `Enter`, change a word and press `Ctrl+S` again. Now there are two versions.
4. Type `/use 1` and press `Enter` to go back to the first one. Version 2 is still there.
5. Press `Ctrl+C` to quit. Everything is saved for the next time.

### Keys and Commands

| Key | Action |
|---|---|
| `←` `→` | Choose a version |
| `Enter` | Edit it, with a live preview of the blocks that will be copied |
| `Ctrl+S` / `Esc` | Save or discard the edit |
| `Tab` | Next file |
| `/` | Show the commands |
| `Ctrl+C` | Quit |

| Command | Action |
|---|---|
| `/use 2` | Make version 2 current and keep the rest |
| `/rollback 2` | Go back to version 2 and delete the later ones |
| `/gc` | Free the blocks no version uses |
| `/new`, `/open`, `/delete` | Manage files |
| `/tour` | Learn how it works in one minute |

The mouse works too. Point at a block to see which versions use it.

### Tests

```sh
make test       # 13 tests, including thousands of random operations against a simple model
make sanitize   # the same tests with AddressSanitizer and UndefinedBehaviorSanitizer
make test-ui    # drives the interface with fixed and random keys (needs Python 3)
make demo       # the console walkthrough in main.cpp
```

## How It Works

**Block maps.** Every version stores the list of blocks that form its content and how many bytes it uses of each one. Versions share a block by listing the same index.

**Writes.** A block is reused when its bytes are still at the same distance from the start or from the end of the file. Inserting a word in the middle therefore copies the block it falls in and shares the rest. Small neighboring pieces are merged into the copy, so repeated edits do not break the file into fragments.

**Reference counters.** Each block counts the versions that use it. Rolling back lowers the counters of the deleted versions. A block that reaches zero stays on disk until `garbage_collect()` frees it.

**Allocation.** Free space is kept as runs of contiguous blocks. A write takes the smallest run where all its new blocks fit, or several runs if none is large enough. Space is reserved before the file changes, so a write that does not fit leaves everything as it was.

**Disk image.** The image holds the files, their versions and the blocks in use, and ends with a checksum. Counters are rebuilt from the block maps when it is opened. Images made by the first release stored raw memory and cannot be opened.

## Constants and Types

- `BLOCK_SIZE`: 4096 bytes, the default block size. The terminal interface uses 64 so that short texts span several blocks.
- `MAX_FILENAME_LENGTH`: 255 bytes
- `MAX_FILES`: 1024
- `NO_BLOCK`: marks the absence of a block, since index 0 is valid
- `fd_t`: file descriptor (`int32_t`)
- `FileMode`: `READ`, `WRITE`, `CREATE`
- `VersionInfo`: number, size, timestamp, changed range, parent version, blocks and their lengths
- `FileStatus`: current size and version, and whether this descriptor has changed the file

## Public API

The library keeps its original names: the header is `cowfs.hpp` and the namespace is `cowfs`.

### Main Functions

#### Constructor

```cpp
COWFileSystem(const std::string& disk_path, size_t disk_size, size_t block_size = BLOCK_SIZE)
```

Opens the disk image at the specified path, or creates it with the indicated size. Throws `std::invalid_argument` if the disk cannot hold one block, and `std::runtime_error` if the image cannot be read, is damaged, or was created with other sizes. An image that cannot be opened is never overwritten.

- **Parameters**:
  - `disk_path`: Path of the file representing the disk
  - `disk_size`: Total disk size in bytes
  - `block_size`: Size of each block in bytes (4096 by default)

#### Destructor

```cpp
~COWFileSystem()
```

Frees resources and saves the current state to disk.

#### Basic File Operations

##### Create a File

```cpp
fd_t create(const std::string& filename)
```

Creates a new, empty file and opens it for writing.

- **Parameters**:
  - `filename`: Name of the file to create
- **Return**: Descriptor of the created file, or -1 on error

##### Open a File

```cpp
fd_t open(const std::string& filename, FileMode mode)
```

Opens an existing file in the system.

- **Parameters**:
  - `filename`: Name of the file to open
  - `mode`: Opening mode (`READ`, `WRITE`, or `CREATE`, which writes and creates the file if it is missing)
- **Return**: Descriptor of the opened file, or -1 on error

##### Read from a File

```cpp
ssize_t read(fd_t fd, void* buffer, size_t size)
```

Reads from the current version, continuing where the last read ended.

- **Parameters**:
  - `fd`: File descriptor
  - `buffer`: Buffer where the read data will be stored
  - `size`: Number of bytes to read
- **Return**: Number of bytes read, or -1 on error

##### Write to a File

```cpp
ssize_t write(fd_t fd, const void* buffer, size_t size)
```

Replaces the whole content of the file, creating a new version. Writing the same content again creates nothing. If the disk is full the file is left as it was.

- **Parameters**:
  - `fd`: File descriptor
  - `buffer`: Buffer with data to write
  - `size`: Number of bytes to write
- **Return**: Number of bytes written, or -1 on error

##### Close a File

```cpp
int close(fd_t fd)
```

Closes an open file.

- **Parameters**:
  - `fd`: Descriptor of the file to close
- **Return**: 0 if closed correctly, -1 on error

##### Remove a File

```cpp
bool remove(const std::string& filename)
```

Deletes a file and its history. Fails if the file is open.

#### Version Management

##### Get Version History

```cpp
std::vector<VersionInfo> get_version_history(fd_t fd)
```

Gets the version history of a file.

- **Parameters**:
  - `fd`: File descriptor
- **Return**: Vector with information from all versions

##### Count Versions

```cpp
size_t get_version_count(fd_t fd)
```

Gets the total number of versions of a file.

- **Parameters**:
  - `fd`: File descriptor
- **Return**: Number of versions

##### Revert to a Previous Version

```cpp
bool revert_to_version(fd_t fd, size_t version)
```

Makes a previous version the current one without deleting more recent versions. The next write starts from it and is added at the end of the history. Needs a descriptor opened for writing.

- **Parameters**:
  - `fd`: File descriptor
  - `version`: Version number to revert to
- **Return**: true if reverted correctly, false on error

##### Rollback to a Previous Version

```cpp
bool rollback_to_version(fd_t fd, size_t version_number)
```

Permanently reverts to a previous version, deleting all subsequent versions. Needs a descriptor opened for writing.

- **Parameters**:
  - `fd`: File descriptor
  - `version_number`: Version number to rollback to
- **Return**: true if rollback was successful, false on error

##### Read Any Version

```cpp
bool read_version(fd_t fd, size_t version, std::vector<uint8_t>& data)
```

Reads a version without changing the current one.

##### Preview a Write

```cpp
VersionInfo preview_write(fd_t fd, size_t base, const void* buffer, size_t size)
```

Returns the block map that writing over version `base` would produce, without writing. Blocks that would be copied appear as `NO_BLOCK`.

#### File System Operations

##### List Files

```cpp
bool list_files(std::vector<std::string>& files)
```

Gets a list of all files in the system.

- **Parameters**:
  - `files`: Vector where file names will be stored
- **Return**: true if operation was successful, false on error

##### Get File Size

```cpp
size_t get_file_size(fd_t fd)
```

Gets the current size of a file.

- **Parameters**:
  - `fd`: File descriptor
- **Return**: File size in bytes

##### Get File Status

```cpp
FileStatus get_file_status(fd_t fd)
```

Gets the current status of a file.

- **Parameters**:
  - `fd`: File descriptor
- **Return**: Structure with file status

#### Memory Management

##### Get Total Memory Usage

```cpp
size_t get_total_memory_usage()
```

Returns the space taken by blocks, including those waiting for the garbage collector.

- **Return**: Total memory usage in bytes

##### Garbage Collection

```cpp
void garbage_collect()
```

Frees the blocks that no version uses. It also runs by itself when a write needs the space.

##### Inspect Blocks

```cpp
size_t get_block_size()
const std::vector<Block>& get_blocks()
```

Each `Block` reports whether it is in use and how many versions reference it.

##### Save

```cpp
bool sync()
```

Saves the disk image. The destructor also does it. The image is written to a temporary file and then renamed, so a failed save keeps the previous one.

## Basic Usage Example

```cpp
#include "cowfs.hpp"
#include <cstring>
#include <iostream>

int main() {
    // Initialize file system
    cowfs::COWFileSystem fs("my_disk.dat", 1024 * 1024);  // 1MB

    // Create a file
    cowfs::fd_t fd = fs.create("example.txt");
    if (fd < 0) {
        std::cerr << "Error creating file" << std::endl;
        return 1;
    }

    // Write data (creates version 1)
    const char* data1 = "Hello, world!";
    fs.write(fd, data1, strlen(data1));

    // Close file
    fs.close(fd);

    // Reopen for reading
    fd = fs.open("example.txt", cowfs::FileMode::READ);
    
    // Read content
    char buffer[100] = {0};
    fs.read(fd, buffer, 100);
    std::cout << "File content: " << buffer << std::endl;

    // Close file
    fs.close(fd);

    return 0;
}
```

## Limitations

- A file, with all its versions, must fit on the disk.
- `write` always replaces the complete content.
- `sync` rewrites the whole image, so it suits small disks.
- It is not safe to use one `COWFileSystem` from several threads at once.
