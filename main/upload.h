#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char post_url[193];
    char webhook_url[193];
    char token[129];
    char last_file[40];
    char last_error[80];
    char import_error[96];
    char goal_error[80];
    int pending;
    int delivered;
    int blocked;
    int unassigned;
    int retrying;
    int held;
    bool busy;
    bool token_set;
} upload_status_t;

void upload_start(void);
void upload_notify(void);
void upload_set_radio_busy(bool busy);
void upload_goal_refresh(const char *watch_id);
bool upload_goal_cache_get(const char *watch_id, char *json, size_t size);
bool upload_goal_cache_store(const char *watch_id, const char *json);
void upload_get_status(upload_status_t *out);
bool upload_get_hub_credentials(char *post_url, size_t url_size, char *token, size_t token_size);
bool upload_configure(const char *post_url, const char *webhook_url, const char *token);
bool upload_watch_id_valid(const char *id);
bool upload_prefix_in_use(const char *prefix);
bool upload_file_set_owner(const char *name, const char *id);
bool upload_file_get_owner(const char *name, char *id, size_t size);
int upload_file_blocked_status(const char *name);
void upload_file_remove_sidecars(const char *name);
void upload_retry_blocked(void);
