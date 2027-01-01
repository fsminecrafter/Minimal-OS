#ifndef MINIMAFS_H
#define MINIMAFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * MinimaFS - MinimalOS Filesystem
 * 
 * Features:
 * - Tree structure with directory descriptors
 * - 4KB alignment for efficient storage
 * - Storage devices mounted as 1:, 2:, 3:, etc.
 * - Tagged file format with metadata
 * - Hidden folder.desc and storage.desc files
 * - Support for executable files
 */

// ===========================================
// CONSTANTS
// ===========================================

#define MINIMAFS_BLOCK_SIZE         4096        // 4KB alignment
#define MINIMAFS_MAX_FILENAME       256         // Max filename length (metadata)
#define MINIMAFS_MAX_ENTRY_NAME     64          // Max name in dir entry (keep struct small)
#define MINIMAFS_MAX_PATH           1024        // Max path length
#define MINIMAFS_MAX_DRIVES         99          // 0: through 99:
#define MINIMAFS_MAX_ROOT_ENTRIES   32768       // Max entries per folder: too many for an array on a stack or in the kernel
#define MINIMAFS_FOLDER_MAX_PARTS   1536        // Blocks a full folder's description can need
#define MINIMAFS_STORAGE_ENTRIES    64          // Entry slots in the storage descriptor
#define MINIMAFS_MAGIC              0x4D494E46  // "MINF"
// Block numbers are 32-bit and 0xFFFFFFFF means "no block", so a volume
// holds at most 0xFFFFFFFE blocks of 4 KiB: just under 16 TiB.
#define MINIMAFS_MAX_BLOCKS         0xFFFFFFFEu

#define MINIMAFS_FOLDER_DESC        "folder.desc"
#define MINIMAFS_STORAGE_DESC       "storage.desc"

// ===========================================
// FILE TYPES
// ===========================================

typedef enum {
    MINIMAFS_TYPE_FILE = 0,
    MINIMAFS_TYPE_DIR,
    MINIMAFS_TYPE_EXECUTABLE,
    MINIMAFS_TYPE_SYMLINK
} minimafs_filetype_t;

// ===========================================
// FILE METADATA
// ===========================================

typedef struct {
    char filename[MINIMAFS_MAX_FILENAME];       // File name
    char filetype[64];                          // text, binary, executable, etc.
    char fileformat[16];                        // txt, bin, elf, etc.
    
    uint32_t file_length;                       // Total length including header
    uint32_t data_length;                       // Data length (excluding header)
    
    char created_date[32];                      // Creation date string
    char last_changed[32];                      // Last modification date
    
    char parent_folder[MINIMAFS_MAX_PATH];      // Parent directory path
    
    bool runnable;                              // Is executable?
    uint64_t entrypoint;                        // Entry point address (if runnable)
    char run_with[MINIMAFS_MAX_PATH];           // Interpreter path (if no entrypoint)
    
    bool hidden;                                // Hidden file?
    
    uint32_t block_offset;                      // Block offset on disk
    uint32_t block_count;                       // Number of blocks
} minimafs_file_metadata_t;

// ===========================================
// DIRECTORY ENTRY
// ===========================================

typedef struct {
    char name[MINIMAFS_MAX_ENTRY_NAME];         // Entry name (short)
    minimafs_filetype_t type;                   // File or directory
    uint32_t block_offset;                      // Where entry starts on disk
    uint32_t block_count;                       // Number of blocks
    bool hidden;                                // Is hidden?
} minimafs_dir_entry_t;

// ===========================================
// DIRECTORY DESCRIPTOR
// ===========================================

// On disk a folder is one block of text, or a chain of them ("NEXT:<block>")
// when its entries need more room. From minimafs_folder_desc_new() only: the
// arrays grow with the folder.
typedef struct {
    char path[MINIMAFS_MAX_PATH];
    uint32_t block_offset;                      // The first block; stays the same for good
    uint32_t part_count;                        // Blocks in `parts` (0 counts as 1)
    uint32_t part_room;
    uint32_t* parts;                            // parts[0] == block_offset
    uint32_t entry_count;
    uint32_t entry_room;
    minimafs_dir_entry_t* entries;
} minimafs_folder_desc_t;

// ===========================================
// STORAGE DESCRIPTOR
// ===========================================

typedef struct {
    uint32_t magic;                             // Magic number (0x4D494E46)
    
    char drive_name[64];                        // Drive name ("1", "mydrive", etc.)
    uint8_t drive_number;                       // Drive number (1-99)
    
    char password[64];                          // Password (empty if none)
    bool password_protected;                    // Is password required?
    
    uint64_t total_size;                        // Total size in bytes
    uint64_t used_size;                         // Used space in bytes
    uint64_t free_size;                         // Free space in bytes
    
    uint32_t total_blocks;                      // Total 4KB blocks
    uint32_t used_blocks;                       // Used blocks
    uint32_t free_blocks;                       // Free blocks
    uint32_t root_block;                        // Root folder.desc block
    
    uint32_t root_entries;                      // Number of root entries
    minimafs_dir_entry_t entries[MINIMAFS_STORAGE_ENTRIES];
    char filesystem_label[64];                  // Volume label
    
    char created_date[32];                      // Creation date
    char last_mounted[32];                      // Last mount date
} minimafs_storage_desc_t;

// ===========================================
// MOUNTED DRIVE
// ===========================================

typedef struct {
    bool mounted;                               // Is drive mounted?
    uint8_t drive_number;                       // 1-99
    char drive_name[64];                        // "1" or "mydrive"
    
    minimafs_storage_desc_t storage_desc;       // Storage descriptor
    
    void* device_handle;                        // Device driver handle
    uint64_t device_offset;                     // Offset on physical device
} minimafs_drive_t;

// ===========================================
// FILE HANDLE
// ===========================================

typedef struct {
    bool open;                                  // Is file open?
    uint8_t drive_number;                       // Which drive
    
    char path[MINIMAFS_MAX_PATH];               // Full path
    minimafs_file_metadata_t metadata;          // File metadata
    
    uint8_t* data;                              // File data (in memory)
    uint8_t inline_data[512];                   // Small-file storage without heap fragmentation
    uint32_t data_size;                         // Size of data
    uint32_t data_capacity;                     // Room in `data`
    uint32_t position;                          // Current read/write position
    
    bool modified;                              // Has file been modified?
    bool read_only;                             // Read-only mode?
    
    // Streaming fields (for large files)
    bool use_streaming;                         // Use streaming instead of loading all data?
    uint32_t file_block_offset;                 // Where the file's blocks start on disk
    uint32_t file_block_count;                  // Number of blocks for this file
    uint32_t data_offset_in_blocks;             // Byte offset of data section from block start
    uint8_t* stream_cache;                      // MINIMAFS_STREAM_BLOCKS blocks of the file
    uint32_t cached_block_index;                // The first block in stream_cache
    uint32_t cached_blocks;                     // How many are in it
} minimafs_file_handle_t;

// ===========================================
// CORE API
// ===========================================

/**
 * Initialize MinimaFS system
 */
void minimafs_init(void);

/**
 * Format a storage device with MinimaFS
 * @param device_handle Device driver handle
 * @param size Total size in bytes
 * @param drive_number Drive number (1-99)
 * @param drive_name Optional drive name (or NULL for default)
 * @return true on success
 */
bool minimafs_format(void* device_handle, uint64_t size, 
                     uint8_t drive_number, const char* drive_name);

/**
 * Mount a MinimaFS drive
 * @param device_handle Device driver handle
 * @param drive_number Drive number (1-99)
 * @return true on success
 */
int minimafs_mount(void* device_handle, uint8_t drive_number);

/**
 * Unmount a drive
 * @param drive_number Drive number
 * @return true on success
 */
bool minimafs_unmount(uint8_t drive_number);

// ===========================================
// FILE OPERATIONS
// ===========================================

/**
 * Open a file
 * @param path Full path (e.g., "1:/etc/config.txt")
 * @param read_only Open in read-only mode?
 * @return File handle or NULL on failure
 */
minimafs_file_handle_t* minimafs_open(const char* path, bool read_only);

/**
 * Close a file, and store what was written to it
 * @param handle File handle
 * @return false when it could not be stored
 */
bool minimafs_close(minimafs_file_handle_t* handle);

/**
 * Read from file
 * @param handle File handle
 * @param buffer Destination buffer
 * @param size Number of bytes to read
 * @return Number of bytes read
 */
uint32_t minimafs_read(minimafs_file_handle_t* handle, void* buffer, uint32_t size);

/**
 * Write to file
 * @param handle File handle
 * @param buffer Source buffer
 * @param size Number of bytes to write
 * @return Number of bytes written
 */
uint32_t minimafs_write(minimafs_file_handle_t* handle, const void* buffer, uint32_t size);

/**
 * Set the length of a file opened for writing: shorter drops the end, longer
 * adds zeros. On disk once the file is closed, like everything written.
 */
bool minimafs_truncate(minimafs_file_handle_t* handle, uint32_t size);

/**
 * Seek to position in file
 * @param handle File handle
 * @param offset offset in bytes
 */
bool minimafs_seek(minimafs_file_handle_t* handle, uint32_t offset);

/**
 * Create a new file
 * @param path Full path
 * @param filetype File type string (e.g., "text")
 * @param fileformat File format (e.g., "txt")
 * @return true on success
 */
bool minimafs_create_file(const char* path, const char* filetype, const char* fileformat);

/**
 * Delete a file
 * @param path Full path
 * @return true on success
 */
bool minimafs_delete_file(const char* path);

// ===========================================
// DIRECTORY OPERATIONS
// ===========================================

/**
 * Create a directory
 * @param path Full path
 * @return true on success
 */
bool minimafs_mkdir(const char* path);

/**
 * Remove a directory
 * @param path Full path
 * @return true on success
 */
bool minimafs_rmdir(const char* path);

/**
 * List directory contents
 * @param path Directory path
 * @param entries Output buffer for entries
 * @param max_entries Maximum entries to return
 * @return Number of entries found
 */
uint32_t minimafs_list_dir(const char* path, minimafs_dir_entry_t* entries, uint32_t max_entries);

/**
 * All of a directory, however large
 * @param path Directory path
 * @param count Output: number of entries
 * @return The entries, for free_mem(); NULL without memory. An empty or
 *         missing directory has 0 entries
 */
minimafs_dir_entry_t* minimafs_list_dir_all(const char* path, uint32_t* count);

/**
 * Check if path exists
 * @param path Full path
 * @return true if exists
 */
bool minimafs_exists(const char* path);

/**
 * Check if path is a directory
 * @param path Full path
 * @return true if directory
 */
bool minimafs_is_dir(const char* path);

/**
 * Cheap metadata snapshot (reads only the folder entry and, for files,
 * the first block of the file).
 */
typedef struct {
    bool is_dir;
    uint64_t size;            // data bytes (0 for directories)
    bool hidden;
    bool runnable;
    char created_date[32];    // as stored ("12Nov2026"), "" if unknown
    char last_changed[32];
} minimafs_stat_t;

/**
 * Stat a file or directory.
 * @param path Full path
 * @param out Output
 * @return false if the path does not exist or the drive is not mounted
 */
bool minimafs_stat(const char* path, minimafs_stat_t* out);

/**
 * Rename/move a file or directory within one drive. Both paths must be
 * fully qualified on the same drive. An existing destination file is
 * replaced (when the source is a file too); an existing destination
 * directory makes the call fail.
 * @return true on success
 */
bool minimafs_rename(const char* from, const char* to);

// ===========================================
// UTILITY FUNCTIONS
// ===========================================

/**
 * Get file metadata
 * @param path Full path
 * @param metadata Output metadata structure
 * @return true on success
 */
bool minimafs_get_metadata(const char* path, minimafs_file_metadata_t* metadata);

/**
 * Set file metadata
 * @param path Full path
 * @param metadata Metadata to set
 * @return true on success
 */
bool minimafs_set_metadata(const char* path, const minimafs_file_metadata_t* metadata);

/**
 * Get storage descriptor
 * @param drive_number Drive number
 * @param desc Output descriptor
 * @return true on success
 */
bool minimafs_get_storage_desc(uint8_t drive_number, minimafs_storage_desc_t* desc);
minimafs_folder_desc_t* minimafs_folder_desc_new(void);     // NULL without memory
void minimafs_folder_desc_free(minimafs_folder_desc_t* desc);
bool minimafs_read_folder_desc(minimafs_drive_t* drive, const char* path,
                               minimafs_folder_desc_t* desc);
bool minimafs_write_folder_desc(minimafs_drive_t* drive, minimafs_folder_desc_t* desc);
bool minimafs_write_file_segments(const char* path,
                                  const void* seg1, uint32_t seg1_len,
                                  const void* seg2, uint32_t seg2_len,
                                  const char* filetype, const char* fileformat);
bool minimafs_append_file(const char* path, const void* data, uint32_t data_len);

/**
 * Parse path into drive and local path
 * @param path Full path (e.g., "1:/etc/config.txt")
 * @param drive_number Output drive number
 * @param local_path Output local path (e.g., "/etc/config.txt")
 * @return true on success
 */
bool minimafs_parse_path(const char* path, uint8_t* drive_number, char* local_path);

/**
 * Get current date/time string
 * @param buffer Output buffer
 * @param size Buffer size
 */
void minimafs_get_datetime(char* buffer, size_t size);

minimafs_drive_t* get_drive(uint8_t drive_number);
void minimafs_scan_directory(minimafs_drive_t* drive, uint32_t block);
void minimafs_refresh_storage_desc(minimafs_drive_t* drive);
bool minimafs_write_storage_desc(minimafs_drive_t* drive);

uint32_t minimafs_tell(minimafs_file_handle_t* handle);
uint32_t minimafs_size(minimafs_file_handle_t* handle);
bool minimafs_eof(minimafs_file_handle_t* handle);
int32_t findinfile(const char* needle, const char* path);
bool minimafs_read_line(minimafs_file_handle_t* handle, char* buffer, size_t buffer_size);
bool getvalfromsplit(const char* str, const char* delimiter, int index, char* output, size_t output_size);
int32_t minimafs_parse_int(const char* str);
bool minimafs_get_config_value(const char* key, const char* path, char* output, size_t output_size);

#endif // MINIMAFS_H
