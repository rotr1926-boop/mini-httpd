#include "mime.h"

#include <stddef.h>
#include <strings.h>

struct mime_entry {
    const char *extension;
    const char *type;
};

static const struct mime_entry MIME_TABLE[] = {
    { "html", "text/html" },
    { "htm", "text/html" },
    { "css", "text/css" },
    { "js", "text/javascript" },
    { "mjs", "text/javascript" },
    { "json", "application/json" },
    { "txt", "text/plain" },
    { "md", "text/markdown" },
    { "xml", "application/xml" },
    { "svg", "image/svg+xml" },
    { "png", "image/png" },
    { "jpg", "image/jpeg" },
    { "jpeg", "image/jpeg" },
    { "gif", "image/gif" },
    { "webp", "image/webp" },
    { "ico", "image/x-icon" },
    { "woff", "font/woff" },
    { "woff2", "font/woff2" },
    { "wasm", "application/wasm" },
    { "pdf", "application/pdf" },
    { "zip", "application/zip" },
    { "mp4", "video/mp4" },
    { "mp3", "audio/mpeg" },
    { "ogg", "audio/ogg" },
    /* A few extra common static-asset types. */
    { "avif", "image/avif" },
    { "bmp", "image/bmp" },
    { "tif", "image/tiff" },
    { "tiff", "image/tiff" },
    { "otf", "font/otf" },
    { "ttf", "font/ttf" },
    { "wav", "audio/wav" },
    { "webm", "video/webm" },
    { "gz", "application/gzip" },
    { "tar", "application/x-tar" },
    { "csv", "text/csv" },
};

const char *mime_type_for_path(const char *path)
{
    static const char *const DEFAULT_TYPE = "application/octet-stream";

    if (path == NULL) {
        return DEFAULT_TYPE;
    }

    /* Only consider the final path component. */
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/') {
            base = p + 1;
        }
    }

    const char *dot = NULL;
    for (const char *p = base; *p != '\0'; p++) {
        if (*p == '.') {
            dot = p;
        }
    }
    if (dot == NULL || dot == base || dot[1] == '\0') {
        return DEFAULT_TYPE;
    }

    const char *ext = dot + 1;
    for (size_t i = 0; i < sizeof(MIME_TABLE) / sizeof(MIME_TABLE[0]); i++) {
        if (strcasecmp(ext, MIME_TABLE[i].extension) == 0) {
            return MIME_TABLE[i].type;
        }
    }
    return DEFAULT_TYPE;
}
