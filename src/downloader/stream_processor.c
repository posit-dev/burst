#include "stream_processor.h"
#include "frame_parser.h"
#include "btrfs_writer.h"
#include "central_dir_parser.h"
#include "zip_structures.h"
#include "profiling.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/xattr.h>
#include <time.h>

// Initial frame buffer capacity (will grow as needed)
#define INITIAL_FRAME_BUFFER_CAPACITY (256 * 1024)

// BURST archives have Start-of-Part frames at 8 MiB boundaries
#define BURST_BASE_ALIGNMENT (8 * 1024 * 1024)

// Forward declarations for internal functions
static int handle_start_of_part_frame(struct part_processor_state *state,
                                      const uint8_t *frame_data, size_t frame_size);
static int handle_local_header(struct part_processor_state *state,
                               const uint8_t *header_data, size_t available_len,
                               size_t *bytes_consumed);
static int handle_zstd_frame(struct part_processor_state *state,
                             const uint8_t *frame_data, size_t compressed_size,
                             uint64_t uncompressed_size);
static int handle_data_descriptor(struct part_processor_state *state,
                                  const uint8_t *descriptor_data);
static int open_output_file(struct part_processor_state *state,
                            struct file_metadata *file_meta,
                            bool continuation);
static int close_output_file(struct part_processor_state *state);
static int ensure_directory_exists(struct part_processor_state *state, const char *path);
static void remember_directory(struct part_processor_state *state, const char *dir, size_t dir_len);


struct part_processor_state *part_processor_create(
    uint32_t part_index,
    struct central_dir_parse_result *cd_result,
    const char *output_dir,
    uint64_t part_size)
{
    if (cd_result == NULL || output_dir == NULL) {
        return NULL;
    }

    if (part_index >= cd_result->num_parts) {
        return NULL;
    }

    struct part_processor_state *state = calloc(1, sizeof(struct part_processor_state));
    if (state == NULL) {
        return NULL;
    }

    state->part_index = part_index;
    state->part_size = part_size;
    state->part_start_offset = (uint64_t)part_index * part_size;
    state->cd_result = cd_result;
    state->output_dir = output_dir;

    // Allocate frame buffer
    state->frame_buffer = malloc(INITIAL_FRAME_BUFFER_CAPACITY);
    if (state->frame_buffer == NULL) {
        free(state);
        return NULL;
    }
    state->frame_buffer_capacity = INITIAL_FRAME_BUFFER_CAPACITY;
    state->frame_buffer_used = 0;

    state->next_entry_idx = 0;
    state->bytes_processed = 0;
    state->state = STATE_INIT;
    state->current_file = NULL;
    state->error_code = 0;
    state->error_message[0] = '\0';
    restore_identity_init(&state->identity, cd_result, output_dir);

    return state;
}

void part_processor_destroy(struct part_processor_state *state)
{
    if (state == NULL) {
        return;
    }

    // Close any open file
    if (state->current_file != NULL) {
        if (state->current_file->fd >= 0) {
            close(state->current_file->fd);
        }
        free(state->current_file->symlink_buffer);
        free(state->current_file->filename);
        free(state->current_file);
    }

    free(state->last_directory);
    free(state->frame_buffer);
    free(state);
}

const char *part_processor_get_error(const struct part_processor_state *state)
{
    if (state == NULL) {
        return "NULL state";
    }
    return state->error_message;
}

int part_processor_process_data(
    struct part_processor_state *state,
    const uint8_t *data,
    size_t data_len)
{
    if (state == NULL || (data == NULL && data_len > 0)) {
        return STREAM_PROC_ERR_INVALID_ARGS;
    }

    if (state->state == STATE_ERROR) {
        return state->error_code;
    }

    if (state->state == STATE_DONE) {
        return STREAM_PROC_SUCCESS;
    }

    // Combine buffered data with new data
    const uint8_t *work_buffer;
    size_t work_len;
    bool using_frame_buffer = false;

    if (state->frame_buffer_used > 0) {
        // Need to combine buffered data with new data
        size_t total_len = state->frame_buffer_used + data_len;
        if (total_len > state->frame_buffer_capacity) {
            // Grow buffer
            size_t new_capacity = state->frame_buffer_capacity * 2;
            while (new_capacity < total_len) {
                new_capacity *= 2;
            }
            uint8_t *new_buffer = realloc(state->frame_buffer, new_capacity);
            if (new_buffer == NULL) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Failed to grow frame buffer to %zu bytes", new_capacity);
                state->state = STATE_ERROR;
                state->error_code = STREAM_PROC_ERR_MEMORY;
                return STREAM_PROC_ERR_MEMORY;
            }
            state->frame_buffer = new_buffer;
            state->frame_buffer_capacity = new_capacity;
        }

        // Append new data to buffer
        memcpy(state->frame_buffer + state->frame_buffer_used, data, data_len);
        state->frame_buffer_used += data_len;

        work_buffer = state->frame_buffer;
        work_len = state->frame_buffer_used;
        using_frame_buffer = true;
    } else {
        work_buffer = data;
        work_len = data_len;
    }

    size_t offset = 0;

    while (offset < work_len) {
        size_t remaining = work_len - offset;
        const uint8_t *ptr = work_buffer + offset;

        // Handle state machine
        switch (state->state) {
        case STATE_INIT: {
            // Check if there's a continuing file for this part
            struct part_files *part = &state->cd_result->parts[state->part_index];
            if (part->continuing_file != NULL) {
                state->state = STATE_CONTINUING_FILE;
            } else {
                state->state = STATE_EXPECT_LOCAL_HEADER;
            }
            continue;  // Re-enter loop with new state
        }

        case STATE_CONTINUING_FILE: {
            // Expect Start-of-Part frame at offset 0
            struct frame_info info;
            int rc = parse_next_frame(ptr, remaining, &info);
            if (rc == STREAM_PROC_NEED_MORE_DATA) {
                goto buffer_remaining;
            }
            if (rc != STREAM_PROC_SUCCESS) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Failed to parse Start-of-Part frame at part %u",
                         state->part_index);
                state->state = STATE_ERROR;
                state->error_code = rc;
                return rc;
            }

            if (info.type != FRAME_BURST_START_OF_PART) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Expected Start-of-Part frame at part %u, got type %d",
                         state->part_index, info.type);
                state->state = STATE_ERROR;
                state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
                return STREAM_PROC_ERR_INVALID_FRAME;
            }

            // Open continuing file with offset from Start-of-Part frame
            rc = handle_start_of_part_frame(state, ptr, info.frame_size);
            if (rc != STREAM_PROC_SUCCESS) {
                return rc;
            }

            offset += info.frame_size;
            state->bytes_processed += info.frame_size;
            state->state = STATE_PROCESSING_FRAMES;
            break;
        }

        case STATE_EXPECT_LOCAL_HEADER: {
            // Check if we've processed all files for this part
            struct part_files *part = &state->cd_result->parts[state->part_index];
            if (state->next_entry_idx >= part->num_entries) {
                state->state = STATE_DONE;
                continue;
            }

            // Parse frame to identify what's next
            struct frame_info info;
            int rc = parse_next_frame(ptr, remaining, &info);
            if (rc == STREAM_PROC_NEED_MORE_DATA) {
                goto buffer_remaining;
            }
            if (rc != STREAM_PROC_SUCCESS) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Failed to parse frame at offset %zu (part %u, part_start=%llu, bytes_processed=%llu, archive_offset=%llu)",
                         offset, state->part_index,
                         (unsigned long long)state->part_start_offset,
                         (unsigned long long)state->bytes_processed,
                         (unsigned long long)(state->part_start_offset + state->bytes_processed + offset));
                state->state = STATE_ERROR;
                state->error_code = rc;
                return rc;
            }

            // Skip padding frames
            if (info.type == FRAME_BURST_PADDING) {
                offset += info.frame_size;
                state->bytes_processed += info.frame_size;
                continue;
            }

            // Central Directory reached - stop processing this part
            if (info.type == FRAME_ZIP_CENTRAL_DIRECTORY) {
                // Validate CD location matches expected offset
                uint64_t actual_cd_offset = state->part_start_offset + state->bytes_processed + offset;
                if (actual_cd_offset != state->cd_result->central_dir_offset) {
                    fprintf(stderr, "Warning: Central Directory found at offset %llu, expected %llu\n",
                            (unsigned long long)actual_cd_offset,
                            (unsigned long long)state->cd_result->central_dir_offset);
                }
                state->state = STATE_DONE;
                break;
            }

            // Should be local header
            if (info.type != FRAME_ZIP_LOCAL_HEADER) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Expected local header, got type %d", info.type);
                state->state = STATE_ERROR;
                state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
                return STREAM_PROC_ERR_INVALID_FRAME;
            }

            // Parse local header
            size_t bytes_consumed;
            rc = handle_local_header(state, ptr, remaining, &bytes_consumed);
            if (rc == STREAM_PROC_NEED_MORE_DATA) {
                goto buffer_remaining;
            }
            if (rc == STREAM_PROC_SKIPPED_PADDING) {
                // Padding LFH was skipped - consume bytes but don't increment entry index
                // and stay in STATE_EXPECT_LOCAL_HEADER to find the next real file
                offset += bytes_consumed;
                state->bytes_processed += bytes_consumed;
                break;
            }
            if (rc != STREAM_PROC_SUCCESS) {
                return rc;
            }

            offset += bytes_consumed;
            state->bytes_processed += bytes_consumed;
            state->next_entry_idx++;

            // Symlinks use STATE_READING_SYMLINK to read raw content
            if (state->current_file && state->current_file->is_symlink) {
                state->state = STATE_READING_SYMLINK;
            } else {
                state->state = STATE_PROCESSING_FRAMES;
            }
            break;
        }

        case STATE_PROCESSING_FRAMES: {
            struct frame_info info;
            int rc = parse_next_frame(ptr, remaining, &info);
            if (rc == STREAM_PROC_NEED_MORE_DATA) {
                goto buffer_remaining;
            }
            if (rc != STREAM_PROC_SUCCESS) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Failed to parse frame at offset %zu (part %u, part_start=%llu, bytes_processed=%llu, archive_offset=%llu)",
                         offset, state->part_index,
                         (unsigned long long)state->part_start_offset,
                         (unsigned long long)state->bytes_processed,
                         (unsigned long long)(state->part_start_offset + state->bytes_processed + offset));
                state->state = STATE_ERROR;
                state->error_code = rc;
                return rc;
            }

            switch (info.type) {
            case FRAME_ZSTD_COMPRESSED:
                // Check if we have the full frame
                if (remaining < info.frame_size) {
                    goto buffer_remaining;
                }
                rc = handle_zstd_frame(state, ptr, info.frame_size, info.uncompressed_size);
                if (rc != STREAM_PROC_SUCCESS) {
                    return rc;
                }
                offset += info.frame_size;
                state->bytes_processed += info.frame_size;
                break;

            case FRAME_BURST_PADDING:
                // Skip padding frame
                offset += info.frame_size;
                state->bytes_processed += info.frame_size;
                break;

            case FRAME_BURST_START_OF_PART: {
                // Start-of-Part frames appear at 8 MiB boundaries in BURST archives.
                // When downloading with part sizes larger than 8 MiB, we encounter
                // these frames within a single download part.
                //
                // Check if this frame is at a valid 8 MiB boundary within the archive.
                uint64_t archive_offset = state->part_start_offset + state->bytes_processed;
                if (archive_offset % BURST_BASE_ALIGNMENT != 0) {
                    snprintf(state->error_message, sizeof(state->error_message),
                             "Start-of-Part frame at non-aligned offset %llu",
                             (unsigned long long)archive_offset);
                    state->state = STATE_ERROR;
                    state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
                    return STREAM_PROC_ERR_INVALID_FRAME;
                }

                // Valid Start-of-Part frame - update current file's write position
                // using the uncompressed offset from the frame
                rc = handle_start_of_part_frame(state, ptr, info.frame_size);
                if (rc != STREAM_PROC_SUCCESS) {
                    return rc;
                }
                offset += info.frame_size;
                state->bytes_processed += info.frame_size;
                break;
            }

            case FRAME_ZIP_DATA_DESCRIPTOR: {
                // End of current file
                // Determine descriptor size based on ZIP64 status from central directory
                size_t descriptor_size;
                if (state->current_file && state->current_file->uses_zip64_descriptor) {
                    descriptor_size = sizeof(struct zip_data_descriptor_zip64);  // 24 bytes
                } else {
                    descriptor_size = sizeof(struct zip_data_descriptor);  // 16 bytes
                }

                rc = handle_data_descriptor(state, ptr);
                if (rc != STREAM_PROC_SUCCESS) {
                    return rc;
                }
                offset += descriptor_size;
                state->bytes_processed += descriptor_size;
                state->state = STATE_EXPECT_LOCAL_HEADER;
                break;
            }

            case FRAME_ZIP_LOCAL_HEADER:
                // Next file started without data descriptor
                // Close current file and process new header
                rc = close_output_file(state);
                if (rc != STREAM_PROC_SUCCESS) {
                    return rc;
                }
                state->state = STATE_EXPECT_LOCAL_HEADER;
                // Don't advance offset - re-parse in new state
                break;

            case FRAME_ZIP_CENTRAL_DIRECTORY: {
                // Central Directory reached - stop processing this part
                // Validate CD location matches expected offset
                uint64_t actual_cd_offset = state->part_start_offset + state->bytes_processed + offset;
                if (actual_cd_offset != state->cd_result->central_dir_offset) {
                    fprintf(stderr, "Warning: Central Directory found at offset %llu, expected %llu\n",
                            (unsigned long long)actual_cd_offset,
                            (unsigned long long)state->cd_result->central_dir_offset);
                }
                rc = close_output_file(state);
                if (rc != STREAM_PROC_SUCCESS) {
                    return rc;
                }
                state->state = STATE_DONE;
                break;
            }

            default:
                snprintf(state->error_message, sizeof(state->error_message),
                         "Unknown frame type %d", info.type);
                state->state = STATE_ERROR;
                state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
                return STREAM_PROC_ERR_INVALID_FRAME;
            }
            break;
        }

        case STATE_READING_SYMLINK: {
            // Read raw symlink content (STORE method - no compression)
            if (state->current_file == NULL || state->current_file->symlink_buffer == NULL) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Reading symlink content but no buffer allocated");
                state->state = STATE_ERROR;
                state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
                return STREAM_PROC_ERR_INVALID_FRAME;
            }

            // Calculate how many bytes we still need
            size_t bytes_needed = state->current_file->expected_total_size -
                                  state->current_file->symlink_bytes_read;
            size_t bytes_to_copy = (remaining < bytes_needed) ? remaining : bytes_needed;

            // Copy raw content to symlink buffer
            memcpy(state->current_file->symlink_buffer + state->current_file->symlink_bytes_read,
                   ptr, bytes_to_copy);
            state->current_file->symlink_bytes_read += bytes_to_copy;
            offset += bytes_to_copy;
            state->bytes_processed += bytes_to_copy;

            // Check if we've read all symlink content
            if (state->current_file->symlink_bytes_read >= state->current_file->expected_total_size) {
                // Close symlink (creates the actual symlink)
                int rc = close_output_file(state);
                if (rc != STREAM_PROC_SUCCESS) {
                    return rc;
                }
                // Symlinks don't have data descriptors, so go directly to next file
                state->state = STATE_EXPECT_LOCAL_HEADER;
            }
            break;
        }

        case STATE_DONE:
            // Consume remaining bytes silently (should be central directory or beyond)
            offset = work_len;
            break;

        case STATE_ERROR:
            return state->error_code;
        }
    }

    // Successfully processed all data
    if (using_frame_buffer) {
        state->frame_buffer_used = 0;
    }
    return STREAM_PROC_SUCCESS;

buffer_remaining:
    // Buffer remaining data for next call
    if (using_frame_buffer) {
        // Already in frame buffer, just update used count
        memmove(state->frame_buffer, work_buffer + offset, work_len - offset);
        state->frame_buffer_used = work_len - offset;
    } else {
        // Copy remaining data to frame buffer
        size_t to_buffer = work_len - offset;
        if (to_buffer > state->frame_buffer_capacity) {
            size_t new_capacity = state->frame_buffer_capacity;
            while (new_capacity < to_buffer) {
                new_capacity *= 2;
            }
            uint8_t *new_buffer = realloc(state->frame_buffer, new_capacity);
            if (new_buffer == NULL) {
                snprintf(state->error_message, sizeof(state->error_message),
                         "Failed to grow frame buffer");
                state->state = STATE_ERROR;
                state->error_code = STREAM_PROC_ERR_MEMORY;
                return STREAM_PROC_ERR_MEMORY;
            }
            state->frame_buffer = new_buffer;
            state->frame_buffer_capacity = new_capacity;
        }
        memcpy(state->frame_buffer, work_buffer + offset, to_buffer);
        state->frame_buffer_used = to_buffer;
    }

    return STREAM_PROC_SUCCESS;
}

int part_processor_finalize(struct part_processor_state *state)
{
    if (state == NULL) {
        return STREAM_PROC_ERR_INVALID_ARGS;
    }

    // Close any open file
    if (state->current_file != NULL) {
        int rc = close_output_file(state);
        if (rc != STREAM_PROC_SUCCESS) {
            return rc;
        }
    }

    // Check for unexpected buffered data
    if (state->frame_buffer_used > 0) {
        snprintf(state->error_message, sizeof(state->error_message),
                 "Unexpected %zu bytes remaining in buffer at end of part",
                 state->frame_buffer_used);
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_UNEXPECTED_EOF;
        return STREAM_PROC_ERR_UNEXPECTED_EOF;
    }

    state->state = STATE_DONE;
    return STREAM_PROC_SUCCESS;
}

static int handle_start_of_part_frame(struct part_processor_state *state,
                                      const uint8_t *frame_data, size_t frame_size)
{
    (void)frame_size;  // Already validated

    // Extract uncompressed offset from frame
    uint64_t uncompressed_offset;
    memcpy(&uncompressed_offset, frame_data + 9, sizeof(uint64_t));

    // If we already have a file open (mid-part Start-of-Part frame), just update
    // the uncompressed offset. This happens when downloading with part sizes
    // larger than 8 MiB - Start-of-Part frames appear at each 8 MiB boundary.
    if (state->current_file != NULL) {
        state->current_file->uncompressed_offset = uncompressed_offset;
        return STREAM_PROC_SUCCESS;
    }

    // No file open yet - this is a continuing file at the start of a downloaded part.
    // Get the continuing file metadata from the part map.
    struct part_files *part = &state->cd_result->parts[state->part_index];
    struct file_metadata *file_meta = part->continuing_file;

    if (file_meta == NULL) {
        snprintf(state->error_message, sizeof(state->error_message),
                 "Start-of-Part frame but no continuing file for part %u",
                 state->part_index);
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
        return STREAM_PROC_ERR_INVALID_FRAME;
    }

    // Open the file for the continuing portion
    int rc = open_output_file(state, file_meta, true);
    if (rc != STREAM_PROC_SUCCESS) {
        return rc;
    }

    // Set uncompressed offset from Start-of-Part frame
    state->current_file->uncompressed_offset = uncompressed_offset;

    return STREAM_PROC_SUCCESS;
}

static int handle_local_header(struct part_processor_state *state,
                               const uint8_t *header_data, size_t available_len,
                               size_t *bytes_consumed)
{
    if (available_len < sizeof(struct zip_local_header)) {
        return STREAM_PROC_NEED_MORE_DATA;
    }

    const struct zip_local_header *lfh = (const struct zip_local_header *)header_data;
    size_t header_size = sizeof(struct zip_local_header) +
                        lfh->filename_length + lfh->extra_field_length;

    if (available_len < header_size) {
        return STREAM_PROC_NEED_MORE_DATA;
    }

    // Check if this is a padding LFH (not in central directory)
    const char *lfh_filename = (const char *)(header_data + sizeof(struct zip_local_header));
    if (lfh->filename_length == PADDING_LFH_FILENAME_LEN &&
        memcmp(lfh_filename, PADDING_LFH_FILENAME, PADDING_LFH_FILENAME_LEN) == 0) {
        // This is a padding LFH - skip it without advancing next_entry_idx
        *bytes_consumed = header_size;
        // State remains STATE_EXPECT_LOCAL_HEADER for next frame
        // Return special code so caller knows not to increment next_entry_idx
        return STREAM_PROC_SKIPPED_PADDING;
    }

    // Get file metadata from central directory
    struct part_files *part = &state->cd_result->parts[state->part_index];
    if (state->next_entry_idx >= part->num_entries) {
        snprintf(state->error_message, sizeof(state->error_message),
                 "Local header found but no more entries expected");
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
        return STREAM_PROC_ERR_INVALID_FRAME;
    }

    struct part_file_entry *entry = &part->entries[state->next_entry_idx];
    struct file_metadata *file_meta = &state->cd_result->files[entry->file_index];

    // Open output file
    int rc = open_output_file(state, file_meta, false);
    if (rc != STREAM_PROC_SUCCESS) {
        return rc;
    }

    // New file starts at offset 0
    state->current_file->uncompressed_offset = 0;

    *bytes_consumed = header_size;
    return STREAM_PROC_SUCCESS;
}

static int handle_zstd_frame(struct part_processor_state *state,
                             const uint8_t *frame_data, size_t compressed_size,
                             uint64_t uncompressed_size)
{
    if (state->current_file == NULL || state->current_file->fd < 0) {
        snprintf(state->error_message, sizeof(state->error_message),
                 "Zstd frame without open output file");
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_INVALID_FRAME;
        return STREAM_PROC_ERR_INVALID_FRAME;
    }

    // Write frame to BTRFS
    int rc = do_write_encoded(
        state->current_file->fd,
        frame_data,
        compressed_size,
        uncompressed_size,
        state->current_file->uncompressed_offset);

    if (rc != BTRFS_WRITER_SUCCESS) {
        snprintf(state->error_message, sizeof(state->error_message),
                 "BTRFS write failed (rc=%d) for file '%s' at uncompressed_offset=%lu, "
                 "part=%u, part_bytes_processed=%lu",
                 rc, state->current_file->filename,
                 (unsigned long)state->current_file->uncompressed_offset,
                 state->part_index, (unsigned long)state->bytes_processed);
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_BTRFS_WRITE;
        return STREAM_PROC_ERR_BTRFS_WRITE;
    }

    // Advance uncompressed offset
    state->current_file->uncompressed_offset += uncompressed_size;

    return STREAM_PROC_SUCCESS;
}

static int handle_data_descriptor(struct part_processor_state *state,
                                  const uint8_t *descriptor_data)
{
    const struct zip_data_descriptor *desc = (const struct zip_data_descriptor *)descriptor_data;

    // Validate CRC if we have it
    if (state->current_file != NULL) {
        // Note: CRC validation would require tracking CRC during decompression
        // For now, just log and close the file
        (void)desc;  // Suppress unused warning
    }

    return close_output_file(state);
}

static mode_t g_process_umask;
static pthread_once_t g_umask_once = PTHREAD_ONCE_INIT;

static void read_process_umask(void)
{
    // umask can only be read by setting it. pthread_once keeps a second thread from reading
    // the 0 set here.
    g_process_umask = umask(0);
    umask(g_process_umask);
}

void restore_identity_init(struct restore_identity *id,
                           const struct central_dir_parse_result *cd_result,
                           const char *output_dir)
{
    pthread_once(&g_umask_once, read_process_umask);
    id->euid = geteuid();
    id->egid = getegid();
    id->umask = g_process_umask;

    // In a setgid directory a new inode takes the directory's group (and, for a directory,
    // its setgid bit). In a directory with a default ACL, a new inode's mode comes from the
    // ACL instead of the umask. Directories that existed before extraction are assumed to have
    // neither, apart from output_dir. Archived ACLs are only set by apply_deferred_metadata,
    // after every entry has been created.
    struct stat st;
    bool output_dir_setgid = stat(output_dir, &st) != 0 || (st.st_mode & S_ISGID);
    bool output_dir_default_acl = getxattr(output_dir, "system.posix_acl_default", NULL, 0) > 0;
    id->new_inode_owner_known = !output_dir_setgid && !output_dir_default_acl &&
                                !(cd_result != NULL && cd_result->may_have_setgid_dirs);
}

/**
 * Set the entry's owner, then its mode, skipping either call when it would change nothing.
 * Owner comes first: chown clears setuid, setgid and security.capability on non-directories.
 * fd < 0 means use the path; symlinks have no mode to set.
 */
static void restore_owner_and_mode(const struct restore_identity *id,
                                   const struct file_context *f, int fd)
{
    bool chowned = false;
    if (f->has_unix_extra && id->euid == 0 &&
        (!f->created || !id->new_inode_owner_known || f->uid != id->euid || f->gid != id->egid)) {
        int rc;
        if (fd >= 0) {
            rc = fchown(fd, f->uid, f->gid);
        } else if (f->is_symlink) {
            rc = lchown(f->filename, f->uid, f->gid);
        } else {
            rc = chown(f->filename, f->uid, f->gid);
        }
        if (rc != 0) {
            fprintf(stderr, "Warning: failed to set ownership on %s: %s\n",
                    f->filename, strerror(errno));
        }
        chowned = true;
    }

    if (!f->has_unix_mode || f->is_symlink) {
        return;
    }
    mode_t want = f->unix_mode & 07777;
    bool chmod_needed =
        !f->created ||
        (f->create_mode & ~id->umask) != want ||
        !id->new_inode_owner_known ||
        // Kept from creation only if nothing cleared them since: chown does, and so does a
        // write by a process without CAP_FSETID
        ((want & (S_ISUID | S_ISGID)) && (chowned || id->euid != 0));
    if (!chmod_needed) {
        return;
    }
    int rc = fd >= 0 ? fchmod(fd, want) : chmod(f->filename, want);
    if (rc != 0) {
        fprintf(stderr, "Warning: failed to set permissions on %s: %s\n",
                f->filename, strerror(errno));
    }
}

/**
 * Set the entry's extended attributes, then its mtime. fd < 0 means use the path,
 * without following a final symlink. Must come after the entry's last write, chown and
 * truncate, which would clear security.capability or move the mtime.
 */
static void apply_xattrs_and_mtime(const struct file_metadata *meta, int fd, const char *path)
{
    // name_len (1) | name | value_len (2, LE) | value, repeated
    const uint8_t *p = meta->xattrs;
    const uint8_t *end = p ? p + meta->xattrs_len : NULL;
    char name[256];
    while (p && p + 1 <= end) {
        size_t name_len = p[0];
        if (p + 1 + name_len + 2 > end) {
            break;
        }
        memcpy(name, p + 1, name_len);
        name[name_len] = '\0';
        size_t value_len = (size_t)p[1 + name_len] | ((size_t)p[2 + name_len] << 8);
        const uint8_t *value = p + 3 + name_len;
        if (value + value_len > end) {
            break;
        }
        int rc = fd >= 0 ? fsetxattr(fd, name, value, value_len, 0)
                         : lsetxattr(path, name, value, value_len, 0);
        if (rc != 0) {
            fprintf(stderr, "Warning: failed to set xattr %s on %s: %s\n", name, path, strerror(errno));
        }
        p = value + value_len;
    }

    if (meta->has_mtime) {
        struct timespec times[2] = {
            { .tv_sec = (time_t)meta->mtime, .tv_nsec = meta->mtime_nsec },
            { .tv_sec = (time_t)meta->mtime, .tv_nsec = meta->mtime_nsec },
        };
        int rc = fd >= 0 ? futimens(fd, times)
                         : utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW);
        if (rc != 0) {
            fprintf(stderr, "Warning: failed to set mtime on %s: %s\n", path, strerror(errno));
        }
    }
}

void apply_deferred_metadata(const struct central_dir_parse_result *result, const char *output_dir)
{
    if (!result || !output_dir) {
        return;
    }
    uint64_t start_ns = burst_profile_get_time_ns();
    uint64_t entries = 0;
    struct restore_identity id;
    restore_identity_init(&id, result, output_dir);

    size_t dir_len = strlen(output_dir);
    for (size_t i = 0; i < result->num_files; i++) {
        const struct file_metadata *meta = &result->files[i];
        size_t name_len = strlen(meta->filename);
        bool is_directory = name_len > 0 && meta->filename[name_len - 1] == '/';
        // Every other entry was finished when its part closed it
        if (!is_directory && !meta->may_span_parts) {
            continue;
        }
        bool is_regular = !is_directory && !meta->is_symlink;
        if (!is_regular && !meta->has_mtime && meta->xattrs_len == 0) {
            continue;
        }

        size_t path_len = dir_len + 1 + name_len + 1;
        char *path = malloc(path_len);
        if (!path) {
            fprintf(stderr, "Warning: out of memory applying metadata\n");
            break;
        }
        snprintf(path, path_len, "%s/%s", output_dir, meta->filename);
        entries++;

        if (!is_regular) {
            // Owner and mode were set when the directory or symlink was created
            apply_xattrs_and_mtime(meta, -1, path);
            free(path);
            continue;
        }

        int fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "Warning: failed to open %s to apply metadata: %s\n", path, strerror(errno));
            free(path);
            continue;
        }
        if (ftruncate(fd, (off_t)meta->uncompressed_size) != 0) {
            fprintf(stderr, "Warning: failed to truncate %s: %s\n", path, strerror(errno));
        }
        // Not created here, so restore_owner_and_mode skips nothing
        struct file_context f = {
            .filename = path,
            .unix_mode = meta->unix_mode,
            .uid = meta->uid,
            .gid = meta->gid,
            .has_unix_mode = meta->has_unix_mode,
            .has_unix_extra = meta->has_unix_extra,
        };
        restore_owner_and_mode(&id, &f, fd);
        apply_xattrs_and_mtime(meta, fd, path);
        close(fd);
        free(path);
    }

    PROFILE_ADD(g_profile_stats.deferred_metadata_count, entries);
    PROFILE_ADD(g_profile_stats.deferred_metadata_time_ns, burst_profile_get_time_ns() - start_ns);
    (void)start_ns;
    (void)entries;
}

static int fail_open(struct part_processor_state *state, int error_code, const char *path,
                     const char *what)
{
    snprintf(state->error_message, sizeof(state->error_message), "%s %s: %s",
             what, path, strerror(errno));
    free(state->current_file->symlink_buffer);
    free(state->current_file->filename);
    free(state->current_file);
    state->current_file = NULL;
    state->state = STATE_ERROR;
    state->error_code = error_code;
    return error_code;
}

static int open_output_file(struct part_processor_state *state,
                            struct file_metadata *file_meta,
                            bool continuation)
{
    // Close any existing file
    if (state->current_file != NULL) {
        int rc = close_output_file(state);
        if (rc != STREAM_PROC_SUCCESS) {
            return rc;
        }
    }

    // Allocate file context
    state->current_file = calloc(1, sizeof(struct file_context));
    if (state->current_file == NULL) {
        snprintf(state->error_message, sizeof(state->error_message),
                 "Failed to allocate file context");
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_MEMORY;
        return STREAM_PROC_ERR_MEMORY;
    }
    struct file_context *f = state->current_file;
    f->fd = -1;

    // Build full output path
    size_t path_len = strlen(state->output_dir) + 1 + strlen(file_meta->filename) + 1;
    f->filename = malloc(path_len);
    if (f->filename == NULL) {
        free(f);
        state->current_file = NULL;
        snprintf(state->error_message, sizeof(state->error_message),
                 "Failed to allocate filename");
        state->state = STATE_ERROR;
        state->error_code = STREAM_PROC_ERR_MEMORY;
        return STREAM_PROC_ERR_MEMORY;
    }
    snprintf(f->filename, path_len, "%s/%s", state->output_dir, file_meta->filename);

    // Check if this is a directory entry (filename ends with '/')
    size_t filename_len = strlen(file_meta->filename);
    bool is_directory = (filename_len > 0 && file_meta->filename[filename_len - 1] == '/');

    // Ensure parent directory exists (handles archives with out-of-order directory entries)
    if (ensure_directory_exists(state, f->filename) != 0) {
        return fail_open(state, STREAM_PROC_ERR_IO, f->filename, "Failed to create parent directory for");
    }

    // Store expected values from central directory
    f->expected_total_size = file_meta->uncompressed_size;
    f->expected_crc32 = file_meta->crc32;

    // Copy Unix metadata for permission restoration
    f->unix_mode = file_meta->unix_mode;
    f->uid = file_meta->uid;
    f->gid = file_meta->gid;
    f->has_unix_mode = file_meta->has_unix_mode;
    f->has_unix_extra = file_meta->has_unix_extra;
    f->is_symlink = file_meta->is_symlink;
    f->is_directory = is_directory;
    f->meta = file_meta;

    // Directories always finish in apply_deferred_metadata: creating a child moves their mtime.
    // Other entries finish there only if another part may still write to them.
    f->defer_metadata = is_directory || continuation || file_meta->may_span_parts;

    // Copy ZIP64 tracking from central directory
    f->uses_zip64_descriptor = file_meta->uses_zip64_descriptor;

    mode_t want = f->unix_mode & 07777;

    // Directories: create with the final mode, then fix up only what mkdir could not set
    if (is_directory) {
        // mkdir ignores setuid/setgid
        f->create_mode = f->has_unix_mode ? (want & 01777) : 0755;
        int mkdir_result;
        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            mkdir_result = mkdir(f->filename, f->create_mode);
        });
        PROFILE_COUNT(g_profile_stats.inode_count);
        if (mkdir_result != 0 && errno != EEXIST) {
            return fail_open(state, STREAM_PROC_ERR_IO, f->filename, "Failed to create directory");
        }
        f->created = (mkdir_result == 0);
        // Its entries usually follow it
        remember_directory(state, f->filename, strlen(f->filename) - 1);

        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            restore_owner_and_mode(&state->identity, f, -1);
        });
        return STREAM_PROC_SUCCESS;
    }

    // Symlinks: allocate buffer for target path instead of opening file
    if (file_meta->is_symlink) {
        f->symlink_buffer_size = file_meta->uncompressed_size + 1;  // +1 for null terminator
        f->symlink_buffer = malloc(f->symlink_buffer_size);
        if (f->symlink_buffer == NULL) {
            errno = ENOMEM;
            return fail_open(state, STREAM_PROC_ERR_MEMORY, f->filename, "Failed to allocate symlink buffer for");
        }
        f->symlink_bytes_read = 0;
        return STREAM_PROC_SUCCESS;
    }

    // Regular file. Never use O_TRUNC: parts may complete out of order, so another part may
    // already have written to a file that spans parts.
    int fd;
    if (f->defer_metadata) {
        // Mode is set once all parts are written; until then every part must be able to reopen it.
        f->create_mode = 0644;
        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            fd = open(f->filename, O_WRONLY | O_CREAT | O_CLOEXEC, f->create_mode);
        });
    } else {
        // Only this part writes the file, so create it with its final mode. O_EXCL tells us
        // whether it is new: then it is empty, and owned by us with exactly that mode.
        f->create_mode = f->has_unix_mode ? want : 0644;
        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            fd = open(f->filename, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, f->create_mode);
            f->created = (fd >= 0);
            if (fd < 0 && errno == EEXIST) {
                fd = open(f->filename, O_WRONLY | O_CREAT | O_CLOEXEC, f->create_mode);
            }
        });
    }
    PROFILE_COUNT(g_profile_stats.inode_count);
    if (fd < 0) {
        return fail_open(state, STREAM_PROC_ERR_IO, f->filename, "Failed to open");
    }
    f->fd = fd;

    return STREAM_PROC_SUCCESS;
}

static int close_output_file(struct part_processor_state *state)
{
    struct file_context *f = state->current_file;
    if (f == NULL) {
        return STREAM_PROC_SUCCESS;
    }

    // Handle symlinks: create symlink from buffered target path
    if (f->is_symlink && f->symlink_buffer != NULL) {
        f->symlink_buffer[f->symlink_bytes_read] = '\0';
        const char *target = (const char *)f->symlink_buffer;

        int symlink_result;
        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            symlink_result = symlink(target, f->filename);
            // Replace an existing entry only when there is one, to save an unlink per symlink
            if (symlink_result != 0 && errno == EEXIST) {
                unlink(f->filename);
                symlink_result = symlink(target, f->filename);
            }
        });
        PROFILE_COUNT(g_profile_stats.inode_count);
        if (symlink_result != 0) {
            // Log but don't fail (symlink may already exist from another part)
            fprintf(stderr, "Warning: failed to create symlink %s -> %s: %s\n",
                    f->filename, target, strerror(errno));
        }
        f->created = (symlink_result == 0);

        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            restore_owner_and_mode(&state->identity, f, -1);
            if (!f->defer_metadata) {
                apply_xattrs_and_mtime(f->meta, -1, f->filename);
            }
        });
    } else if (f->fd >= 0) {
        // Time the entire file finalization block as a single measurement
        PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
            // A file another part may write to is truncated, chowned and chmodded once, in
            // apply_deferred_metadata. Otherwise a file we created is empty before our writes,
            // so it needs truncating only if the writes fell short of its size.
            if (!f->defer_metadata) {
                if (!f->created || f->uncompressed_offset != f->expected_total_size) {
                    if (ftruncate(f->fd, (off_t)f->expected_total_size) != 0) {
                        fprintf(stderr, "Warning: failed to truncate %s: %s\n",
                                f->filename, strerror(errno));
                    }
                }
                restore_owner_and_mode(&state->identity, f, f->fd);
                apply_xattrs_and_mtime(f->meta, f->fd, f->filename);
            }
            close(f->fd);
            f->fd = -1;
        });
        PROFILE_COUNT(g_profile_stats.inode_count);  // Count as one "finalize" operation
    }

    free(f->symlink_buffer);
    free(f->filename);
    free(f);
    state->current_file = NULL;

    return STREAM_PROC_SUCCESS;
}

// Like mkdir -p, but tries the deepest directory first: when only that one is missing, or none,
// it takes one mkdir instead of one per path component.
static int make_dirs(char *dir)
{
    if (mkdir(dir, 0755) == 0 || errno == EEXIST) {
        return 0;
    }
    if (errno == ENOENT) {
        char *slash = strrchr(dir, '/');
        if (slash != NULL && slash != dir) {
            *slash = '\0';
            int rc = make_dirs(dir);
            *slash = '/';
            if (rc == 0 && (mkdir(dir, 0755) == 0 || errno == EEXIST)) {
                return 0;
            }
        }
    }
    // mkdir can fail with another error, such as EROFS or EACCES, on a directory that exists
    struct stat st;
    return (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}

// Records dir (dir_len bytes, no trailing slash) as existing.
static void remember_directory(struct part_processor_state *state, const char *dir, size_t dir_len)
{
    char *copy = malloc(dir_len + 1);
    if (copy == NULL) {
        return;  // Only a cache
    }
    memcpy(copy, dir, dir_len);
    copy[dir_len] = '\0';
    free(state->last_directory);
    state->last_directory = copy;
}

// Ensure the directory holding path exists. Entries of one directory are usually adjacent in an
// archive, so the last directory ensured is remembered and costs no syscall the next time.
static int ensure_directory_exists(struct part_processor_state *state, const char *path)
{
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;  // A directory entry's own trailing slash
    }
    size_t parent_len = len;
    while (parent_len > 0 && path[parent_len - 1] != '/') {
        parent_len--;
    }
    while (parent_len > 1 && path[parent_len - 1] == '/') {
        parent_len--;
    }
    if (parent_len == 0) {
        return 0;
    }
    if (state->last_directory != NULL && strlen(state->last_directory) == parent_len &&
        memcmp(state->last_directory, path, parent_len) == 0) {
        return 0;
    }

    char *parent = malloc(parent_len + 1);
    if (parent == NULL) {
        return -1;
    }
    memcpy(parent, path, parent_len);
    parent[parent_len] = '\0';
    int rc;
    PROFILE_TIME_BLOCK(g_profile_stats.inode_time_ns, {
        rc = make_dirs(parent);
    });
    PROFILE_COUNT(g_profile_stats.inode_count);
    if (rc == 0) {
        free(state->last_directory);
        state->last_directory = parent;
    } else {
        free(parent);
    }
    return rc;
}
