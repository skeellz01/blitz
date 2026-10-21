#ifndef BLITZ_BRIDGE_JSON_H
#define BLITZ_BRIDGE_JSON_H
#include "downloader.h"
#include "vendor/cjson/cJSON.h"
#define BRIDGE_VERSION 1
// bj_string borrows from its JSON tree. Encoders return owned cJSON trees;
// decoded records/settings/snapshots own strings and use their normal clear helpers.
const char *bj_string(const cJSON *object, const char *key);
void bj_u64(cJSON *object, const char *key, uint64_t value);
void bj_i64(cJSON *object, const char *key, int64_t value);
int bj_read_u64(const cJSON *object, const char *key, uint64_t *value);
int bj_read_i64(const cJSON *object, const char *key, int64_t *value);
cJSON *bj_record(const db_record_t *record);
int bj_read_record(const cJSON *json, db_record_t *record);
cJSON *bj_snapshot(const downloader_snapshot_t *snapshot);
int bj_read_snapshot(const cJSON *json, downloader_snapshot_t *snapshot);
cJSON *bj_settings(const settings_t *settings);
int bj_read_settings(const cJSON *json, settings_t *settings);
cJSON *bj_parse(const char *text, size_t size);
#endif
