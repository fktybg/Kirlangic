#ifndef KR_EXPORT_H
#define KR_EXPORT_H

#include "html_parser.h"
#include <stdint.h>
#include <stdio.h>

int kr_export_txt_fp(const kr_doc *doc, FILE *fp);
int kr_export_txt_file(const kr_doc *doc, const char *path);

int kr_export_md_fp(const kr_doc *doc, FILE *fp);
int kr_export_md_file(const kr_doc *doc, const char *path);

int kr_export_archive_fd(const kr_doc *doc, int fd, uint32_t viewport_w);
int kr_export_archive_file(const kr_doc *doc, const char *path, uint32_t viewport_w);

#endif /* KR_EXPORT_H */
