// written by tools/sites64.py from the //@ lines of heap.c: do not edit
#pragma once
static struct site S_malloc_plt = {0x409380, 0xD4456412, 0x6, "malloc_plt", 0};
static struct site S_free_plt = {0x409CF0, 0x30BD649E, 0x6, "free_plt", 0};
static struct site S_realloc_plt = {0x408930, 0x6AEDF2EF, 0x6, "realloc_plt", 0};
static struct site S_new_plt = {0x409CE0, 0x6369E5A6, 0x6, "new_plt", 0};
static struct site S_newa_plt = {0x409E40, 0x4AC633D5, 0x6, "newa_plt", 0};
static struct site S_newnt_plt = {0x409AD0, 0x9E8DB3B7, 0x6, "newnt_plt", 0};
static struct site S_delnt_plt = {0x40A2F0, 0xE239D1BB, 0x6, "delnt_plt", 0};
static struct site S_dela_plt = {0x4096A0, 0xC9434D91, 0x6, "dela_plt", 0};
static struct site S_opdelete = {0x3587A40, 0xD1722EA7, 0x29, "opdelete", 0};
static struct site S_custom_free = {0x525FD0, 0xD4A42797, 0x27, "custom_free", 0};
