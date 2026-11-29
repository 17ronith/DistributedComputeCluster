#ifndef UI_H
#define UI_H

#include <stdio.h>

void ui_init(void);
void ui_set_interactive(int interactive);
void ui_set_prompt_active(int active);
int  ui_is_prompt_active(void);
void ui_show_prompt(void);
void ui_hide_prompt(void);
void ui_event(const char *text);
void ui_error(const char *msg);
void ui_info(const char *msg);
void ui_reply_ok(const char *text);
void ui_verbatim(const char *line);

#endif /* UI_H */
