#ifndef CACHE_H
#define CACHE_H

#include "../common/proto.h"


// (default 512) Scans what's already there, like after a restart.
void cache_init(void);
const char *cache_dir(void);

// Path of the cached file with this hash, or NULL if we don't have it.
const char *cache_find(const char *sha1);

// Takes a fully received file (tmp_path), checks its hash really is sha1 and moves it into the cache. it then evicts least recently used files until we're under the limit. Returns the cached path, or NULL if the hash was wrong. *evicted is set to 1 if anything was deleted (tell the scheduler).

const char *cache_add(const char *tmp_path, const char *sha1, const char *name, int *evicted);

// A job started from / finished with this file. 
void cache_use(int job_id, const char *sha1);
void cache_release(int job_id);

// Every hash we hold, for MSG_CACHE_INVENTORY. Returns the count.
int cache_list(struct sha1_hex *out, int max);

#endif