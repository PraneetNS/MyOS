#ifndef _LIBINTENT_INTENT_H
#define _LIBINTENT_INTENT_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <intent_protocol.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*intent_skill_handler_t)(const char* skill, const char* args_json,
                                      char* result_json, size_t result_cap,
                                      char* err_buf, size_t err_cap,
                                      void* udata);

int intent_connect(void);
void intent_close(int fd);

int intent_register_skill(int fd, const char* name, const char* description,
                          const char* input_schema_json, const char* output_schema_json,
                          bool sensitive, intent_skill_handler_t handler, void* udata);

int intent_unregister_skill(int fd, const char* name);

int intent_serve(int fd);

/* For providers with their own event loop: handle one message, waiting up to timeout_ms for it.
 * Returns 0, -ETIMEDOUT when nothing came, or -1 when the bus is gone. */
int intent_serve_one(int fd, int timeout_ms);
/* Calls that came in during registration. Serve these before polling the descriptor. */
int intent_pending(void);

/* A handler that cannot answer yet keeps intent_current_call(), returns INTENT_DEFERRED and
 * answers later with intent_reply(). text is the JSON result, or the error message. */
#define INTENT_DEFERRED (-7777)
uint32_t intent_current_call(void);
int intent_reply(int fd, uint32_t call_id, bool ok, const char* text);
void intent_break_serve(void);

int intent_call(int fd, const char* skill, const char* json_args,
                char* json_result, size_t result_cap, int timeout_ms);

int intent_list_skills(int fd, char* out_json, size_t cap);
/* Only the skills this caller may call, each with its "input_schema". */
int intent_list_callable(int fd, char* out_json, size_t cap);
int intent_list_approvals(int fd, char* out_json, size_t cap);
int intent_resolve_approval(int fd, uint32_t approval_id, bool approved,
                            char* err_buf, size_t err_cap);
int intent_get_stats(int fd, char* out_json, size_t cap);

int intent_get_caller_agent(void);
int intent_get_caller_pid(void);
const char* intent_get_caller_principal(void);

#ifdef __cplusplus
}
#endif

#endif /* _LIBINTENT_INTENT_H */
