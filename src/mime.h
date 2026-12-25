#ifndef MINI_HTTPD_MIME_H
#define MINI_HTTPD_MIME_H

/*
 * Return the MIME type for a filesystem path based on its extension.
 * The comparison is case-insensitive. Unknown or missing extensions map
 * to "application/octet-stream".
 */
const char *mime_type_for_path(const char *path);

#endif /* MINI_HTTPD_MIME_H */
