#ifndef OSN_COMMON_LOG_H
#define OSN_COMMON_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

void log_set_worker_id(int id);
int  log_get_worker_id(void);
void log_line(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#ifdef __cplusplus
}
#endif

#endif /* OSN_COMMON_LOG_H */
