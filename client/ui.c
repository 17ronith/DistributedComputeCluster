#include "ui.h"
#include <stdio.h>
#include <string.h>

static int prompt_active = 0;
static int interactive_mode = 1;

void ui_init(void)
{
    prompt_active = 0;
    interactive_mode = 1;
}

void ui_set_interactive(int interactive)
{
    interactive_mode = interactive;
}

void ui_set_prompt_active(int active)
{
    prompt_active = active;
}

int ui_is_prompt_active(void)
{
    return prompt_active;
}

void ui_show_prompt(void)
{
    if (interactive_mode && !prompt_active) {
        printf("client> ");
        fflush(stdout);
        prompt_active = 1;
    }
}

void ui_hide_prompt(void)
{
    if (interactive_mode && prompt_active) {
        printf("\r\033[K");
        fflush(stdout);
        prompt_active = 0;
    }
}

void ui_event(const char *text)
{
    if (interactive_mode && prompt_active) {
        printf("\r\033[K[Event] %s\n", text);
        printf("client> ");
        fflush(stdout);
    } else {
        printf("[Event] %s\n", text);
        fflush(stdout);
    }
}

void ui_error(const char *msg)
{
    printf("[Client] Error: %s\n", msg);
    fflush(stdout);
}

void ui_info(const char *msg)
{
    printf("[Client] %s\n", msg);
    fflush(stdout);
}

void ui_reply_ok(const char *text)
{
    printf("[Client] %s\n", text);
    fflush(stdout);
}

void ui_verbatim(const char *line)
{
    printf("%s\n", line);
    fflush(stdout);
}
