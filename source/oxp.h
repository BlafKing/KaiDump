#pragma once

#include <stddef.h>
#include <stdint.h>

#include <switch.h>

#include "nup.h"

/* OXP (Ounce eXtended Package) 0.6 writer. Like TAR, it packs a prepared
   content tree; the tree must stay open while the archive is in use. */

/* The package would lack a section the format requires (Code or Control). */
#define OXP_ERROR_INCOMPLETE_PROGRAM 204

typedef struct OxpArchive OxpArchive;

/* application_id is the parent of the DLC in the package. */
Result oxpPrepare(OxpArchive **out_archive, NupArchive *tree,
                  uint64_t application_id);

/* Uncompressed size of all sections: the work oxpHash and oxpWriteDirect
   report through processed_bytes. */
uint64_t oxpContentSize(const OxpArchive *archive);

/* Compresses and hashes everything without storing it. Required before
   oxpArchiveSize and oxpArchiveRead. */
Result oxpHash(OxpArchive *archive, NupCancelCallback cancelled,
               void *cancel_user, uint64_t *processed_bytes);

/* Writes the package in one pass, then fills in its header and tables. */
Result oxpWriteDirect(const char *output_path, OxpArchive *archive,
                      NupCancelCallback cancelled, void *cancel_user,
                      uint64_t *processed_bytes);

uint64_t oxpArchiveSize(const OxpArchive *archive);
Result oxpArchiveRead(OxpArchive *archive, uint64_t offset, void *buffer,
                      size_t size, size_t *bytes_read);
void oxpArchiveClose(OxpArchive *archive);
