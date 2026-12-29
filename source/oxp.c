#include "oxp.h"
#include "tar.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <zlib.h>
#include <zstd.h>

#include <switch/crypto/sha256.h>

/* Section numbers in comments refer to the OXP 0.6 specification. */

#define OXP_HEADER_SIZE 0xE4
#define OXP_HEADER_HASH 0xC4
#define OXP_PROGRAM_SIZE 0x30
#define OXP_SECTION_SIZE 0x70
#define OXP_BLOCK_SIZE 0x30
#define OXP_ALIGN 16
#define OXP_NO_PROGRAM UINT32_MAX
#define OXP_NO_LANGUAGE 0xFFFF
#define OXP_CANCELED MAKERESULT(Module_Libnx, 200)

/* 256 KiB: the largest block §12.2 recommends for content that is run from
   the package. */
#define OXP_BLOCK_EXPONENT 18
#define OXP_BLOCK_BYTES ((size_t)1 << OXP_BLOCK_EXPONENT)
/* Blocks read from the source at once. */
#define OXP_READ_BLOCKS 4
/* Compression runs on the console, and twice for FTP and USB. */
#define OXP_ZSTD_LEVEL 1

enum {
    OXP_SECTION_CODE = 0x0001,
    OXP_SECTION_DATA = 0x0002,
    OXP_SECTION_CONTROL = 0x0003,
    OXP_SECTION_LOGO = 0x0004,
    OXP_SECTION_MANUAL = 0x0005,
    OXP_SECTION_LEGAL = 0x0006,
    OXP_SECTION_SIGNATURE = 0x0009,
    OXP_SECTION_SIGNATURE_STATE = 0x000A,
    OXP_SECTION_LANGUAGE = 0x000B,
};

enum {
    OXP_FLAG_ZSTD = 1 << 0,
};

/* §8.1 */
enum {
    OXP_SIGNATURE_UNAVAILABLE = 0x01,
    OXP_SIGNATURE_UNVERIFIED = 0x02,
    OXP_REASON_NONE = 0x00,
    OXP_REASON_NOT_PROVIDED = 0x01,
};

void log_line(const char *format, ...);

/* A run of a section's uncompressed content: bytes in memory (data) or a
   file of the content tree (path). */
typedef struct {
    uint64_t start;
    uint64_t size;
    const uint8_t *data;
    char *path;
} OxpSegment;

typedef struct {
    uint16_t type;
    uint16_t flags;
    uint32_t program;
    uint32_t id;
    uint16_t language;
    uint64_t size;
    uint64_t data_offset;
    uint64_t stored_size;
    uint32_t block_count;
    /* The block table, inside the archive's prefix. */
    uint64_t table_offset;
    uint8_t hash[32];
    OxpSegment *segments;
    size_t segment_count;
    size_t segment_capacity;
    /* Memory the segments point to and this section owns. */
    uint8_t *storage;
} OxpSection;

typedef struct {
    uint8_t type;
    uint16_t main_language;
    uint32_t parent;
    uint64_t title_id;
    uint32_t version;
    uint64_t parent_id;
} OxpProgram;

typedef struct {
    uint16_t raw;
    char label[65];
} OxpLanguage;

/* A block as it is in the file, in file order. Block tables can refer to one
   more than once (§12.6). */
typedef struct {
    uint64_t offset;
    uint32_t section;
    uint32_t block;
} OxpStored;

struct OxpArchive {
    NupArchive *tree;
    OxpProgram *programs;
    size_t program_count;
    OxpSection *sections;
    size_t section_count;
    size_t section_capacity;
    OxpLanguage *languages;
    size_t language_count;
    size_t language_capacity;
    uint64_t content_size;

    /* Everything before the section data: header, program table, language
       table, section index and block tables. */
    uint8_t *prefix;
    size_t prefix_size;
    uint64_t programs_offset;
    uint64_t languages_offset;
    uint32_t languages_size;
    uint64_t index_offset;
    uint32_t index_size;
    uint64_t copy_offset;
    uint64_t file_size;
    bool complete;

    OxpStored *stored;
    size_t stored_count;
    /* Open addressing by block hash: index into stored plus one, 0 if free. */
    uint32_t *slots;
    size_t slot_count;
    uint64_t shared_bytes;

    ZSTD_CCtx *zstd;
    uint8_t *raw;
    uint8_t *packed;
    size_t packed_capacity;
    /* The stored block kept in raw or packed for oxpArchiveRead. */
    const uint8_t *cached;
    size_t cached_index;
};

static Result io_error(void) {
    return MAKERESULT(Module_Libnx, LibnxError_IoError);
}

static Result out_of_memory(void) {
    return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
}

static uint64_t align_up(uint64_t value) {
    return (value + OXP_ALIGN - 1) & ~(uint64_t)(OXP_ALIGN - 1);
}

static void put16(uint8_t *out, uint16_t value) {
    for (int i = 0; i < 2; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static void put32(uint8_t *out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static void put64(uint8_t *out, uint64_t value) {
    for (int i = 0; i < 8; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static uint32_t get32(const uint8_t *in) {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= (uint32_t)in[i] << (8 * i);
    return value;
}

static uint64_t get64(const uint8_t *in) {
    return get32(in) | (uint64_t)get32(in + 4) << 32;
}

static bool grow_array(void **array, size_t *capacity, size_t wanted,
                       size_t element_size) {
    if (*capacity >= wanted) return true;
    size_t next = *capacity ? *capacity * 2 : 16;
    while (next < wanted) next *= 2;
    void *grown = realloc(*array, next * element_size);
    if (!grown) return false;
    *array = grown;
    *capacity = next;
    return true;
}

/* Sections --------------------------------------------------------------- */

/* The returned section is only valid until the next one is added. */
static OxpSection *add_section(OxpArchive *archive, uint16_t type,
                               uint32_t program, uint16_t language) {
    if (!grow_array((void **)&archive->sections, &archive->section_capacity,
                    archive->section_count + 1, sizeof(*archive->sections)))
        return NULL;
    uint32_t id = 1;
    for (size_t i = 0; i < archive->section_count; ++i)
        if (archive->sections[i].program == program) ++id;
    OxpSection *section = &archive->sections[archive->section_count++];
    *section = (OxpSection){
        .type = type,
        .program = program,
        .id = id,
        .language = language,
    };
    return section;
}

/* Takes ownership of path. */
static Result add_segment(OxpSection *section, const uint8_t *data, char *path,
                          uint64_t size) {
    if (!size) {
        free(path);
        return 0;
    }
    if (!grow_array((void **)&section->segments, &section->segment_capacity,
                    section->segment_count + 1, sizeof(*section->segments))) {
        free(path);
        return out_of_memory();
    }
    section->segments[section->segment_count++] = (OxpSegment){
        .start = section->size,
        .size = size,
        .data = data,
        .path = path,
    };
    section->size += size;
    return 0;
}

static Result read_section(OxpArchive *archive, const OxpSection *section,
                           uint64_t offset, uint8_t *output, size_t size) {
    size_t low = 0;
    size_t high = section->segment_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const OxpSegment *segment = &section->segments[middle];
        if (segment->start + segment->size <= offset) low = middle + 1;
        else high = middle;
    }
    for (; size && low < section->segment_count; ++low) {
        const OxpSegment *segment = &section->segments[low];
        const uint64_t within = offset - segment->start;
        const size_t wanted = segment->size - within > size
            ? size : (size_t)(segment->size - within);
        if (segment->data) {
            memcpy(output, segment->data + within, wanted);
        } else {
            size_t got = 0;
            Result result = nupTreeRead(archive->tree, segment->path, within,
                                        output, wanted, &got);
            if (R_FAILED(result)) return result;
            if (got != wanted) return io_error();
        }
        output += wanted;
        offset += wanted;
        size -= wanted;
    }
    return size ? io_error() : 0;
}

/* File system payloads (§8.2) -------------------------------------------- */

typedef struct {
    char *path;
    uint64_t size;
} PayloadFile;

typedef struct {
    PayloadFile *files;
    size_t count;
    size_t capacity;
    uint64_t names_size;
} PayloadList;

static char *join_path(const char *parent, const char *name) {
    const size_t parent_size = strlen(parent);
    const size_t name_size = strlen(name);
    if (parent_size + 1 + name_size + 1 > FS_MAX_PATH) return NULL;
    char *path = malloc(parent_size + 1 + name_size + 1);
    if (!path) return NULL;
    memcpy(path, parent, parent_size);
    path[parent_size] = '/';
    memcpy(path + parent_size + 1, name, name_size + 1);
    return path;
}

static Result list_files(NupArchive *tree, const char *directory,
                         size_t root_size, PayloadList *list) {
    NupTreeEntry *entry = malloc(sizeof(*entry));
    if (!entry) return out_of_memory();
    Result result = 0;
    for (size_t i = 0; R_SUCCEEDED(result) &&
                       nupTreeList(tree, directory, i, entry); ++i) {
        char *path = join_path(directory, entry->name);
        if (!path) {
            result = out_of_memory();
        } else if (entry->directory) {
            result = list_files(tree, path, root_size, list);
            free(path);
        } else if (!grow_array((void **)&list->files, &list->capacity,
                               list->count + 1, sizeof(*list->files))) {
            free(path);
            result = out_of_memory();
        } else {
            list->files[list->count++] = (PayloadFile){path, entry->size};
            list->names_size += strlen(path) - root_size;
        }
    }
    free(entry);
    return result;
}

/* §8.2: files go in byte order of their full path. All paths of a list share
   the same root. */
static int compare_files(const void *left, const void *right) {
    return strcmp(((const PayloadFile *)left)->path,
                  ((const PayloadFile *)right)->path);
}

static Result add_payload_section(OxpArchive *archive, uint16_t type,
                                  uint32_t program, const char *directory) {
    const size_t root_size = strlen(directory) + 1;
    PayloadList list = {0};
    Result result = list_files(archive->tree, directory, root_size, &list);
    if (R_SUCCEEDED(result) &&
        (list.count > UINT32_MAX || list.names_size > UINT32_MAX))
        result = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (list.count > 1)
        qsort(list.files, list.count, sizeof(*list.files), compare_files);

    OxpSection *section = NULL;
    const size_t table_size = 8 + list.count * 24 + (size_t)list.names_size;
    if (R_SUCCEEDED(result)) {
        section = add_section(archive, type, program, OXP_NO_LANGUAGE);
        if (section) section->storage = calloc(1, table_size);
        if (!section || !section->storage) result = out_of_memory();
    }
    if (R_SUCCEEDED(result)) {
        section->flags = OXP_FLAG_ZSTD;
        uint8_t *table = section->storage;
        uint8_t *names = table + 8 + list.count * 24;
        uint32_t name_at = 0;
        uint64_t data_at = table_size;
        put32(table, (uint32_t)list.count);
        for (size_t i = 0; i < list.count; ++i) {
            const char *name = list.files[i].path + root_size;
            const size_t name_size = strlen(name);
            uint8_t *record = table + 8 + i * 24;
            put32(record + 0x00, name_at);
            put16(record + 0x04, (uint16_t)name_size);
            put64(record + 0x08, list.files[i].size ? data_at : 0);
            put64(record + 0x10, list.files[i].size);
            memcpy(names + name_at, name, name_size);
            name_at += (uint32_t)name_size;
            data_at += list.files[i].size;
        }
        result = add_segment(section, table, NULL, table_size);
    }
    for (size_t i = 0; i < list.count; ++i) {
        if (R_SUCCEEDED(result))
            result = add_segment(section, NULL, list.files[i].path,
                                 list.files[i].size);
        else
            free(list.files[i].path);
    }
    free(list.files);
    return result;
}

/* Signature (§8.1, §11) --------------------------------------------------- */

static Result add_signature_sections(OxpArchive *archive, uint32_t program,
                                     const NupPackageInfo *package) {
    char *npdm_path = NULL;
    NupTreeEntry *npdm = malloc(sizeof(*npdm));
    if (!npdm) return out_of_memory();
    /* FsCodeInfo.is_signed */
    if (package->code_info && package->code_info[0x1A0]) {
        npdm_path = join_path(package->prefix, "exefs/main.npdm");
        if (!npdm_path) {
            free(npdm);
            return out_of_memory();
        }
        if (!nupTreeStat(archive->tree, npdm_path, npdm) || npdm->directory) {
            free(npdm_path);
            npdm_path = NULL;
        }
    }
    const uint64_t npdm_size = npdm_path ? npdm->size : 0;
    free(npdm);

    /* KaiDump copies the signature without checking it. */
    static const uint8_t unverified[2] = {
        OXP_SIGNATURE_UNVERIFIED, OXP_REASON_NONE,
    };
    static const uint8_t unavailable[2] = {
        OXP_SIGNATURE_UNAVAILABLE, OXP_REASON_NOT_PROVIDED,
    };
    const uint8_t *state = npdm_path ? unverified : unavailable;

    if (npdm_path) {
        OxpSection *section = add_section(archive, OXP_SECTION_SIGNATURE,
                                          program, OXP_NO_LANGUAGE);
        Result result = section
            ? add_segment(section, package->code_info, NULL, NUP_CODE_INFO_SIZE)
            : out_of_memory();
        if (R_FAILED(result)) {
            free(npdm_path);
            return result;
        }
        result = add_segment(section, NULL, npdm_path, npdm_size);
        if (R_FAILED(result)) return result;
    }
    OxpSection *section = add_section(archive, OXP_SECTION_SIGNATURE_STATE,
                                      program, OXP_NO_LANGUAGE);
    return section ? add_segment(section, state, NULL, 2) : out_of_memory();
}

/* Control and languages (§8.4, §9) --------------------------------------- */

/* NACP title order. Icon files use the same names. */
static const char *const g_nacp_languages[16] = {
    "AmericanEnglish", "BritishEnglish", "Japanese", "French", "German",
    "LatinAmericanSpanish", "Spanish", "Italian", "Dutch", "CanadianFrench",
    "Portuguese", "Russian", "Korean", "TraditionalChinese",
    "SimplifiedChinese", "BrazilianPortuguese",
};
#define NACP_MAX_LANGUAGES 32

/* Index of a language in the package's table, adding it if needed. */
static bool language_index(OxpArchive *archive, uint16_t raw,
                           const char *label, uint16_t *out) {
    for (size_t i = 0; i < archive->language_count; ++i) {
        if (archive->languages[i].raw != raw ||
            strcmp(archive->languages[i].label, label))
            continue;
        *out = (uint16_t)i;
        return true;
    }
    if (archive->language_count >= OXP_NO_LANGUAGE ||
        !grow_array((void **)&archive->languages, &archive->language_capacity,
                    archive->language_count + 1, sizeof(*archive->languages)))
        return false;
    OxpLanguage *language = &archive->languages[archive->language_count];
    language->raw = raw;
    snprintf(language->label, sizeof(language->label), "%s", label);
    *out = (uint16_t)archive->language_count++;
    return true;
}

static Result add_language_section(OxpArchive *archive, uint32_t program,
                                   uint16_t raw, const char *label,
                                   const NacpLanguageEntry *entry,
                                   const NupControlFile *icon) {
    uint16_t language = 0;
    if (!language_index(archive, raw, label, &language))
        return out_of_memory();
    OxpSection *section = add_section(archive, OXP_SECTION_LANGUAGE, program,
                                      language);
    if (!section) return out_of_memory();

    const size_t title = entry ? strnlen(entry->name, sizeof(entry->name)) : 0;
    const size_t author =
        entry ? strnlen(entry->author, sizeof(entry->author)) : 0;
    section->storage = malloc(8 + title + author);
    if (!section->storage) return out_of_memory();
    put16(section->storage + 0, (uint16_t)title);
    put16(section->storage + 2, (uint16_t)author);
    put32(section->storage + 4, icon ? icon->size : 0);
    if (title) memcpy(section->storage + 8, entry->name, title);
    if (author) memcpy(section->storage + 8 + title, entry->author, author);
    if (archive->programs[program].main_language == OXP_NO_LANGUAGE && title)
        archive->programs[program].main_language = language;

    Result result = add_segment(section, section->storage, NULL,
                                8 + title + author);
    if (R_SUCCEEDED(result) && icon)
        result = add_segment(section, icon->data, NULL, icon->size);
    return result;
}

/* The titles of a NACP: 16 plain entries, or 32 deflated ones. */
static NacpLanguageEntry *read_titles(const NupControlFile *control) {
    NacpLanguageEntry *entries = calloc(NACP_MAX_LANGUAGES, sizeof(*entries));
    NacpStruct *nacp = malloc(sizeof(*nacp));
    if (!entries || !nacp) {
        free(entries);
        free(nacp);
        return NULL;
    }
    memcpy(nacp, control->data, sizeof(*nacp));
    if (nacp->titles_data_format == 1) {
        size_t input = nacp->lang_data.compressed_data.buffer_size;
        if (input > sizeof(nacp->lang_data.compressed_data.buffer))
            input = sizeof(nacp->lang_data.compressed_data.buffer);
        z_stream stream = {0};
        stream.next_in = nacp->lang_data.compressed_data.buffer;
        stream.avail_in = (uInt)input;
        stream.next_out = (Bytef *)entries;
        stream.avail_out = NACP_MAX_LANGUAGES * sizeof(*entries);
        int zresult = inflateInit2(&stream, -15);
        if (zresult == Z_OK) zresult = inflate(&stream, Z_FINISH);
        inflateEnd(&stream);
        if (zresult != Z_STREAM_END) {
            log_line("oxp-titles-inflate-failed zlib=%d", zresult);
            memset(entries, 0, NACP_MAX_LANGUAGES * sizeof(*entries));
        }
    } else {
        memcpy(entries, nacp->lang_data.lang, sizeof(nacp->lang_data.lang));
    }
    free(nacp);
    return entries;
}

/* The language of an icon_<Language>.dat file, or false for other files. */
static bool icon_language(const NupControlFile *file, char *out, size_t size) {
    const size_t length = strlen(file->name);
    if (length <= 9 || strncmp(file->name, "icon_", 5) ||
        strcmp(file->name + length - 4, ".dat"))
        return false;
    snprintf(out, size, "%.*s", (int)(length - 9), file->name + 5);
    return true;
}

static Result add_control_sections(OxpArchive *archive, uint32_t program,
                                   const NupPackageInfo *package) {
    const NupControlFile *control = NULL;
    for (size_t i = 0; i < package->control_file_count; ++i)
        if (!strcmp(package->control_files[i].name, "control.nacp") &&
            package->control_files[i].size == sizeof(NacpStruct))
            control = &package->control_files[i];
    if (!control) {
        log_line("oxp-control-missing title=%016llX",
                 (unsigned long long)package->title_id);
        return MAKERESULT(Module_Libnx, OXP_ERROR_INCOMPLETE_PROGRAM);
    }
    OxpSection *section = add_section(archive, OXP_SECTION_CONTROL, program,
                                      OXP_NO_LANGUAGE);
    Result result = section
        ? add_segment(section, control->data, NULL, control->size)
        : out_of_memory();
    if (R_FAILED(result)) return result;

    NacpLanguageEntry *entries = read_titles(control);
    if (!entries) return out_of_memory();
    bool icon_used[NUP_MAX_CONTROL_FILES] = {0};
    for (uint16_t i = 0; R_SUCCEEDED(result) && i < NACP_MAX_LANGUAGES; ++i) {
        char label[65];
        if (i < 16) snprintf(label, sizeof(label), "%s", g_nacp_languages[i]);
        else snprintf(label, sizeof(label), "nacp-%u", i);
        const NupControlFile *icon = NULL;
        for (size_t j = 0; !icon && j < package->control_file_count; ++j) {
            char name[65];
            if (!icon_language(&package->control_files[j], name,
                               sizeof(name)) || strcmp(name, label))
                continue;
            icon = &package->control_files[j];
            icon_used[j] = true;
        }
        if (!entries[i].name[0] && !icon) continue;
        result = add_language_section(archive, program, i, label, &entries[i],
                                      icon);
    }
    free(entries);

    /* Icons of a language this list does not know keep the game's name for
       it, with an unknown raw value (§9.1). */
    for (size_t j = 0; R_SUCCEEDED(result) && j < package->control_file_count;
         ++j) {
        char name[65];
        if (icon_used[j] ||
            !icon_language(&package->control_files[j], name, sizeof(name)))
            continue;
        result = add_language_section(archive, program, 0xFFFF, name, NULL,
                                      &package->control_files[j]);
    }
    return result;
}

/* Layout ----------------------------------------------------------------- */

static bool tree_has_directory(NupArchive *tree, const char *path) {
    NupTreeEntry *entry = malloc(sizeof(*entry));
    const bool found = entry && nupTreeStat(tree, path, entry) &&
                       entry->directory;
    free(entry);
    return found;
}

/* §4.1.1: the base or programs A and B come first. */
static int program_rank(const NupPackageInfo *package) {
    switch (package->program_type) {
        case OXP_PROGRAM_BASE:
        case OXP_PROGRAM_EDITION_A: return 0;
        case OXP_PROGRAM_EDITION_B: return 1;
        default: return 2;
    }
}

static Result add_program(OxpArchive *archive, const NupPackageInfo *package,
                          uint64_t application_id) {
    const uint32_t index = (uint32_t)archive->program_count++;
    OxpProgram *program = &archive->programs[index];
    *program = (OxpProgram){
        .type = package->program_type,
        .main_language = OXP_NO_LANGUAGE,
        .parent = OXP_NO_PROGRAM,
        .title_id = package->title_id,
        .version = package->version,
    };
    const bool game = program_rank(package) < 2;
    if (!game) {
        program->parent_id = application_id;
        if (index && archive->programs[0].title_id == application_id)
            program->parent = 0;
    }

    char path[FS_MAX_PATH];
    snprintf(path, sizeof(path), "%s/exefs", package->prefix);
    const bool has_code = tree_has_directory(archive->tree, path);
    if (game && !has_code) {
        log_line("oxp-code-missing title=%016llX",
                 (unsigned long long)package->title_id);
        return MAKERESULT(Module_Libnx, OXP_ERROR_INCOMPLETE_PROGRAM);
    }
    Result result = has_code
        ? add_payload_section(archive, OXP_SECTION_CODE, index, path) : 0;
    snprintf(path, sizeof(path), "%s/romfs", package->prefix);
    if (R_SUCCEEDED(result) && tree_has_directory(archive->tree, path))
        result = add_payload_section(archive, OXP_SECTION_DATA, index, path);
    static const struct {
        uint16_t type;
        const char *name;
    } optional[] = {
        {OXP_SECTION_LOGO, "logo"},
        {OXP_SECTION_MANUAL, "manual"},
        {OXP_SECTION_LEGAL, "legal"},
    };
    for (size_t i = 0; R_SUCCEEDED(result) && i < 3; ++i) {
        snprintf(path, sizeof(path), "%s/%s", package->prefix,
                 optional[i].name);
        if (tree_has_directory(archive->tree, path))
            result = add_payload_section(archive, optional[i].type, index,
                                         path);
    }
    if (R_SUCCEEDED(result) && game)
        result = add_control_sections(archive, index, package);
    /* §8: DLC has no program, so no signature to declare either. */
    if (R_SUCCEEDED(result) && has_code)
        result = add_signature_sections(archive, index, package);
    return result;
}

/* Places every region and writes the tables that are known before the data
   is compressed. */
static Result build_prefix(OxpArchive *archive) {
    uint64_t at = align_up(OXP_HEADER_SIZE);
    archive->programs_offset = at;
    at = align_up(at + archive->program_count * OXP_PROGRAM_SIZE);
    archive->languages_offset = at;
    for (size_t i = 0; i < archive->language_count; ++i)
        archive->languages_size +=
            4 + (uint32_t)strlen(archive->languages[i].label);
    at = align_up(at + archive->languages_size);
    archive->index_offset = at;
    archive->index_size =
        (uint32_t)(archive->section_count * OXP_SECTION_SIZE);
    at = align_up(at + archive->index_size);
    uint64_t total_blocks = 0;
    for (size_t i = 0; i < archive->section_count; ++i) {
        OxpSection *section = &archive->sections[i];
        const uint64_t blocks =
            (section->size + OXP_BLOCK_BYTES - 1) >> OXP_BLOCK_EXPONENT;
        if (blocks > UINT32_MAX)
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        section->block_count = (uint32_t)blocks;
        section->table_offset = at;
        at = align_up(at + blocks * OXP_BLOCK_SIZE);
        archive->content_size += section->size;
        total_blocks += blocks;
    }
    /* Block table offsets are 32-bit (§6.2), so the tables precede the
       data. */
    if (at > UINT32_MAX) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    archive->prefix_size = (size_t)at;
    archive->prefix = calloc(1, archive->prefix_size);
    archive->slot_count = 16;
    while (archive->slot_count < total_blocks * 2) archive->slot_count *= 2;
    archive->slots = malloc(archive->slot_count * sizeof(*archive->slots));
    archive->stored = malloc((size_t)(total_blocks ? total_blocks : 1) *
                             sizeof(*archive->stored));
    if (!archive->prefix || !archive->slots || !archive->stored)
        return out_of_memory();

    uint8_t *record = archive->prefix + archive->programs_offset;
    for (size_t i = 0; i < archive->program_count; ++i) {
        const OxpProgram *program = &archive->programs[i];
        record[0x00] = program->type;
        put16(record + 0x02, program->main_language);
        put32(record + 0x04, program->parent);
        put64(record + 0x08, program->title_id);
        put32(record + 0x10, program->version);
        put64(record + 0x18, program->parent_id);
        record += OXP_PROGRAM_SIZE;
    }
    record = archive->prefix + archive->languages_offset;
    for (size_t i = 0; i < archive->language_count; ++i) {
        const OxpLanguage *language = &archive->languages[i];
        const size_t length = strlen(language->label);
        put16(record, language->raw);
        put16(record + 2, (uint16_t)length);
        memcpy(record + 4, language->label, length);
        record += 4 + length;
    }
    return 0;
}

/* Fills in the section index and header once every block is known. */
static void finish_prefix(OxpArchive *archive) {
    uint8_t *index = archive->prefix + archive->index_offset;
    for (size_t i = 0; i < archive->section_count; ++i) {
        const OxpSection *section = &archive->sections[i];
        uint8_t *record = index + i * OXP_SECTION_SIZE;
        put16(record + 0x00, section->type);
        put16(record + 0x02, section->flags);
        put32(record + 0x04, section->program);
        put32(record + 0x08, section->id);
        put16(record + 0x0C, section->language);
        put64(record + 0x10, section->data_offset);
        put64(record + 0x18, section->size);
        put64(record + 0x20, section->stored_size);
        put32(record + 0x28, (uint32_t)section->table_offset);
        put32(record + 0x2C, section->block_count);
        record[0x30] = OXP_BLOCK_EXPONENT;
        memcpy(record + 0x38, section->hash, sizeof(section->hash));
    }

    uint8_t *header = archive->prefix;
    memset(header, 0, OXP_HEADER_SIZE);
    memcpy(header, "OXP\0", 4);
    put16(header + 0x04, 0);
    put16(header + 0x06, 6);
    put64(header + 0x08, archive->programs_offset);
    put32(header + 0x10, (uint32_t)archive->program_count);
    put64(header + 0x14, archive->index_offset);
    put32(header + 0x1C, (uint32_t)archive->section_count);
    put64(header + 0x20, archive->file_size);
    put64(header + 0x28, archive->copy_offset);
    put32(header + 0x30, archive->index_size);
    sha256CalculateHash(header + 0x34, index, archive->index_size);
    put64(header + 0x54, archive->languages_offset);
    put32(header + 0x5C, archive->languages_size);
    sha256CalculateHash(header + 0x60,
                        archive->prefix + archive->languages_offset,
                        archive->languages_size);
    sha256CalculateHash(header + 0x80,
                        archive->prefix + archive->programs_offset,
                        archive->program_count * OXP_PROGRAM_SIZE);
    uint8_t hash[32];
    sha256CalculateHash(hash, header, OXP_HEADER_SIZE);
    memcpy(header + OXP_HEADER_HASH, hash, sizeof(hash));
}

Result oxpPrepare(OxpArchive **out_archive, NupArchive *tree,
                  uint64_t application_id) {
    if (!out_archive || !tree)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_archive = NULL;
    OxpArchive *archive = calloc(1, sizeof(*archive));
    if (!archive) return out_of_memory();
    archive->tree = tree;
    archive->packed_capacity = ZSTD_compressBound(OXP_BLOCK_BYTES);
    archive->raw = malloc(OXP_BLOCK_BYTES * OXP_READ_BLOCKS);
    archive->packed = malloc(archive->packed_capacity);
    archive->zstd = ZSTD_createCCtx();

    size_t count = 0;
    NupPackageInfo package;
    while (nupTreePackage(tree, count, &package)) ++count;
    archive->programs = calloc(count ? count : 1, sizeof(*archive->programs));
    Result result = 0;
    if (!archive->raw || !archive->packed || !archive->zstd ||
        !archive->programs)
        result = out_of_memory();
    else if (!count)
        result = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    for (int rank = 0; rank < 3; ++rank)
        for (size_t i = 0; R_SUCCEEDED(result) && i < count; ++i)
            if (nupTreePackage(tree, i, &package) &&
                program_rank(&package) == rank)
                result = add_program(archive, &package, application_id);
    if (R_SUCCEEDED(result)) result = build_prefix(archive);
    if (R_FAILED(result)) {
        oxpArchiveClose(archive);
        return result;
    }
    *out_archive = archive;
    return 0;
}

uint64_t oxpContentSize(const OxpArchive *archive) {
    return archive ? archive->content_size : 0;
}

uint64_t oxpArchiveSize(const OxpArchive *archive) {
    return archive && archive->complete ? archive->file_size : 0;
}

/* Data ------------------------------------------------------------------- */

/* The stored form of a block: raw itself, or its zstd frame in packed. The
   same input always gives the same frame, which FTP and USB rely on. */
static Result pack_block(OxpArchive *archive, const OxpSection *section,
                         const uint8_t *raw, size_t size,
                         const uint8_t **out, size_t *out_size) {
    if (!(section->flags & OXP_FLAG_ZSTD)) {
        *out = raw;
        *out_size = size;
        return 0;
    }
    const size_t packed = ZSTD_compressCCtx(
        archive->zstd, archive->packed, archive->packed_capacity, raw, size,
        OXP_ZSTD_LEVEL);
    if (ZSTD_isError(packed)) {
        log_line("oxp-compress-failed error=%s", ZSTD_getErrorName(packed));
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    *out = archive->packed;
    *out_size = packed;
    return 0;
}

static Result write_output(FILE *output, const void *data, size_t size,
                           uint64_t offset) {
    if (!output || !size) return 0;
    errno = 0;
    if (fwrite(data, 1, size, output) == size) return 0;
    log_line("oxp-write-failed offset=%llu size=%zu errno=%d native=0x%08x",
             (unsigned long long)offset, size, errno, fsdevGetLastResult());
    /* Buffered writes can fail up to one buffer after the limit. */
    if (errno == EFBIG ||
        (offset + size > UINT32_MAX && offset <= UINT32_MAX + 0x200000ULL))
        return MAKERESULT(Module_Libnx, TAR_ERROR_FAT32_LIMIT);
    return io_error();
}

static Result pad_output(FILE *output, uint64_t *position) {
    static const uint8_t zeros[OXP_ALIGN] = {0};
    const uint64_t aligned = align_up(*position);
    Result result = write_output(output, zeros, (size_t)(aligned - *position),
                                 *position);
    *position = aligned;
    return result;
}

static uint8_t *block_entry(const OxpArchive *archive, uint32_t section,
                            uint32_t block) {
    return archive->prefix + archive->sections[section].table_offset +
           (uint64_t)block * OXP_BLOCK_SIZE;
}

/* Places the block whose size and hash are already in its table entry. If an
   equal one of the same codec is in the file, the entry refers to that and
   false is returned; otherwise the block goes at position. */
static bool place_block(OxpArchive *archive, uint32_t section, uint32_t block,
                        uint64_t position) {
    uint8_t *entry = block_entry(archive, section, block);
    const uint16_t codec = archive->sections[section].flags & OXP_FLAG_ZSTD;
    size_t slot = (size_t)get64(entry + 0x10) & (archive->slot_count - 1);
    for (; archive->slots[slot];
         slot = (slot + 1) & (archive->slot_count - 1)) {
        const OxpStored *other = &archive->stored[archive->slots[slot] - 1];
        const uint8_t *other_entry =
            block_entry(archive, other->section, other->block);
        if ((archive->sections[other->section].flags & OXP_FLAG_ZSTD) !=
                codec ||
            memcmp(other_entry + 0x08, entry + 0x08, OXP_BLOCK_SIZE - 0x08))
            continue;
        put64(entry, other->offset);
        return false;
    }
    archive->stored[archive->stored_count] =
        (OxpStored){position, section, block};
    archive->slots[slot] = (uint32_t)++archive->stored_count;
    put64(entry, position);
    return true;
}

/* Compresses and hashes every section, writing it to output if there is
   one. */
static Result process_sections(OxpArchive *archive, FILE *output,
                               NupCancelCallback cancelled, void *cancel_user,
                               uint64_t *processed_bytes) {
    archive->complete = false;
    archive->cached = NULL;
    archive->stored_count = 0;
    archive->shared_bytes = 0;
    memset(archive->slots, 0, archive->slot_count * sizeof(*archive->slots));
    uint64_t position = archive->prefix_size;
    for (size_t i = 0; i < archive->section_count; ++i) {
        OxpSection *section = &archive->sections[i];
        Result result = pad_output(output, &position);
        if (R_FAILED(result)) return result;
        section->data_offset = position;
        uint32_t block = 0;
        uint64_t total = 0;
        uint64_t first = position;
        bool contiguous = true;
        Sha256Context content;
        sha256ContextCreate(&content);
        for (uint64_t offset = 0; offset < section->size;) {
            const uint64_t left = section->size - offset;
            const size_t chunk = left > OXP_BLOCK_BYTES * OXP_READ_BLOCKS
                ? OXP_BLOCK_BYTES * OXP_READ_BLOCKS : (size_t)left;
            result = read_section(archive, section, offset, archive->raw,
                                  chunk);
            if (R_FAILED(result)) return result;
            sha256ContextUpdate(&content, archive->raw, chunk);
            for (size_t at = 0; at < chunk; at += OXP_BLOCK_BYTES) {
                const size_t size = chunk - at > OXP_BLOCK_BYTES
                    ? OXP_BLOCK_BYTES : chunk - at;
                const uint8_t *stored = NULL;
                size_t stored_size = 0;
                result = pack_block(archive, section, archive->raw + at, size,
                                    &stored, &stored_size);
                if (R_FAILED(result)) return result;
                uint8_t *entry = block_entry(archive, (uint32_t)i, block);
                put32(entry + 0x08, (uint32_t)stored_size);
                sha256CalculateHash(entry + 0x10, stored, stored_size);
                if (place_block(archive, (uint32_t)i, block, position)) {
                    result = write_output(output, stored, stored_size,
                                          position);
                    if (R_FAILED(result)) return result;
                    position += stored_size;
                } else {
                    archive->shared_bytes += stored_size;
                }
                if (!block) first = get64(entry);
                if (get64(entry) != first + total) contiguous = false;
                total += stored_size;
                ++block;
            }
            offset += chunk;
            if (processed_bytes) *processed_bytes += chunk;
            if (cancelled && cancelled(cancel_user)) return OXP_CANCELED;
        }
        /* The data of a section is one range of the file, unless some of its
           blocks are elsewhere. These two fields then give only the range
           this section added (§12.6); readers use the block table. */
        if (contiguous) {
            section->data_offset = first;
            section->stored_size = total;
        } else {
            section->stored_size = position - section->data_offset;
        }
        sha256ContextGetHash(&content, section->hash);
    }
    Result result = pad_output(output, &position);
    if (R_FAILED(result)) return result;
    archive->copy_offset = position;
    archive->file_size = position + archive->index_size;
    finish_prefix(archive);
    archive->complete = true;
    log_line("oxp-blocks stored=%zu shared-bytes=%llu", archive->stored_count,
             (unsigned long long)archive->shared_bytes);
    return write_output(output, archive->prefix + archive->index_offset,
                        archive->index_size, archive->copy_offset);
}

Result oxpHash(OxpArchive *archive, NupCancelCallback cancelled,
               void *cancel_user, uint64_t *processed_bytes) {
    if (!archive) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (processed_bytes) *processed_bytes = 0;
    return process_sections(archive, NULL, cancelled, cancel_user,
                            processed_bytes);
}

Result oxpWriteDirect(const char *output_path, OxpArchive *archive,
                      NupCancelCallback cancelled, void *cancel_user,
                      uint64_t *processed_bytes) {
    if (!output_path || !archive)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (processed_bytes) *processed_bytes = 0;
    FILE *output = fopen(output_path, "wb+");
    if (!output) {
        log_line("oxp-write-open-failed path=%s errno=%d native=0x%08x",
                 output_path, errno, fsdevGetLastResult());
        return io_error();
    }
    void *output_buffer = malloc(1024 * 1024);
    if (output_buffer &&
        setvbuf(output, output_buffer, _IOFBF, 1024 * 1024) != 0) {
        free(output_buffer);
        output_buffer = NULL;
    }
    /* Still zeros here, so an unfinished file is never taken for an OXP. */
    Result result = write_output(output, archive->prefix,
                                 archive->prefix_size, 0);
    if (R_SUCCEEDED(result))
        result = process_sections(archive, output, cancelled, cancel_user,
                                  processed_bytes);
    if (R_SUCCEEDED(result) &&
        (fseeko(output, 0, SEEK_SET) != 0 ||
         fwrite(archive->prefix, 1, archive->prefix_size, output) !=
             archive->prefix_size))
        result = io_error();
    if (fclose(output) != 0 && R_SUCCEEDED(result)) result = io_error();
    free(output_buffer);
    return result;
}

/* Rebuilds a stored block and checks it against the hash in the table. */
static Result load_block(OxpArchive *archive, size_t index) {
    if (archive->cached && archive->cached_index == index) return 0;
    archive->cached = NULL;
    const uint32_t section_index = archive->stored[index].section;
    const uint32_t block = archive->stored[index].block;
    const OxpSection *section = &archive->sections[section_index];
    const uint8_t *entry = block_entry(archive, section_index, block);
    const uint64_t offset = (uint64_t)block << OXP_BLOCK_EXPONENT;
    const size_t size = section->size - offset > OXP_BLOCK_BYTES
        ? OXP_BLOCK_BYTES : (size_t)(section->size - offset);
    Result result = read_section(archive, section, offset, archive->raw, size);
    const uint8_t *stored = NULL;
    size_t stored_size = 0;
    if (R_SUCCEEDED(result))
        result = pack_block(archive, section, archive->raw, size, &stored,
                            &stored_size);
    if (R_FAILED(result)) return result;
    uint8_t hash[32];
    sha256CalculateHash(hash, stored, stored_size);
    if (stored_size != get32(entry + 0x08) ||
        memcmp(hash, entry + 0x10, sizeof(hash))) {
        log_line("oxp-block-changed section=%u type=%u block=%u",
                 section_index, section->type, block);
        return io_error();
    }
    archive->cached = stored;
    archive->cached_index = index;
    return 0;
}

Result oxpArchiveRead(OxpArchive *archive, uint64_t offset, void *buffer,
                      size_t size, size_t *bytes_read) {
    if (!archive || !archive->complete || !buffer || !bytes_read)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *bytes_read = 0;
    if (offset >= archive->file_size) return 0;
    if (size > archive->file_size - offset)
        size = (size_t)(archive->file_size - offset);
    uint8_t *output = buffer;
    while (size) {
        const uint8_t *source = NULL;  /* NULL: alignment padding */
        uint64_t available = 0;
        if (offset < archive->prefix_size) {
            source = archive->prefix + offset;
            available = archive->prefix_size - offset;
        } else if (offset >= archive->copy_offset) {
            source = archive->prefix + archive->index_offset +
                     (offset - archive->copy_offset);
            available = archive->file_size - offset;
        } else {
            /* The last stored block that starts at or before offset. */
            size_t low = 0;
            size_t high = archive->stored_count;
            while (low < high) {
                size_t middle = low + (high - low) / 2;
                if (archive->stored[middle].offset <= offset) low = middle + 1;
                else high = middle;
            }
            const uint64_t next = low < archive->stored_count
                ? archive->stored[low].offset : archive->copy_offset;
            available = next - offset;
            if (low--) {
                const OxpStored *stored = &archive->stored[low];
                const uint64_t within = offset - stored->offset;
                const uint32_t stored_size = get32(
                    block_entry(archive, stored->section, stored->block) +
                    0x08);
                if (within < stored_size) {
                    Result result = load_block(archive, low);
                    if (R_FAILED(result)) return result;
                    source = archive->cached + within;
                    available = stored_size - within;
                }
            }
        }
        const size_t amount = available > size ? size : (size_t)available;
        if (source) memcpy(output, source, amount);
        else memset(output, 0, amount);
        output += amount;
        offset += amount;
        size -= amount;
        *bytes_read += amount;
    }
    return 0;
}

void oxpArchiveClose(OxpArchive *archive) {
    if (!archive) return;
    for (size_t i = 0; i < archive->section_count; ++i) {
        OxpSection *section = &archive->sections[i];
        for (size_t j = 0; j < section->segment_count; ++j)
            free(section->segments[j].path);
        free(section->segments);
        free(section->storage);
    }
    free(archive->sections);
    free(archive->programs);
    free(archive->languages);
    free(archive->prefix);
    free(archive->stored);
    free(archive->slots);
    free(archive->raw);
    free(archive->packed);
    ZSTD_freeCCtx(archive->zstd);
    free(archive);
}
