#ifndef __OLLAMA_H__
#define __OLLAMA_H__

/*
 * Local ollama client.
 *
 * This module is pure Win32 + cJSON: it never calls Pro/TOOLKIT, so it can be
 * reused or tested outside Creo.  All strings are UTF-8.
 */

#include <wchar.h>

#define OLLAMA_HOST "127.0.0.1"
#define OLLAMA_PORT 11434
#define OLLAMA_API "/api/chat"

/* model pre-filled in the dialog */
#define OLLAMA_DEFAULT_MODEL L"qwen2.5-coder:latest"

/* system prompt file, looked up in the toolkit text directory */
#define OLLAMA_PROMPT_FILE L"OllamaSystemPrompt.txt"

/* outcome of a chat request */
typedef enum
{
    OLLAMA_OK = 0,       /* answer received */
    OLLAMA_ERR_CONNECT,  /* cannot reach the local service */
    OLLAMA_ERR_RESPONSE, /* reply is not valid JSON, or empty */
    OLLAMA_ERR_SERVICE   /* server reported an error, text returned */
} OllamaStatus;

/* one entry of the conversation sent to /api/chat */
typedef struct
{
    const char *role;    /* "system", "user" or "assistant" */
    const char *content; /* UTF-8 */
} OllamaMessage;

/* called for every piece of the answer, on the thread that runs the request */
typedef void (*OllamaChunkFn)(void *context, const char *chunk);

/* reads a whole UTF-8 text file (BOM and trailing blanks removed).
   returns a malloc'ed string, caller frees; NULL on failure */
char *OllamaReadTextFile(const wchar_t *path);

/*
 * Sends the whole conversation with stream=true and returns the answer as
 * UTF-8 (caller frees).  on_chunk may be NULL; when given it is called for
 * each piece as it arrives, so the caller can show it immediately.
 * On failure returns NULL, except for OLLAMA_ERR_SERVICE where the server
 * message is returned as the answer.
 */
char *OllamaChatStream(const char *model, const OllamaMessage *messages, int message_count, OllamaChunkFn on_chunk, void *context, OllamaStatus *status);

#endif
