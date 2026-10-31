#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <wininet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "ollama.h"

/* ------------------------------------------------------------------------- */
/*                                 file access                                */
/* ------------------------------------------------------------------------- */

char *OllamaReadTextFile(const wchar_t *path)
{
    HANDLE file;
    DWORD size;
    DWORD got = 0;
    char *buffer;
    char *start;

    if (path == NULL)
        return NULL;

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return NULL;

    size = GetFileSize(file, NULL);
    if (size == 0 || size == INVALID_FILE_SIZE)
    {
        CloseHandle(file);
        return NULL;
    }

    buffer = (char *)malloc(size + 1);
    if (buffer == NULL)
    {
        CloseHandle(file);
        return NULL;
    }

    if (!ReadFile(file, buffer, size, &got, NULL))
    {
        free(buffer);
        CloseHandle(file);
        return NULL;
    }

    CloseHandle(file);

    buffer[got] = '\0';

    /* drop a UTF-8 BOM if the file was saved with one */
    start = buffer;
    if ((unsigned char)start[0] == 0xEF && (unsigned char)start[1] == 0xBB && (unsigned char)start[2] == 0xBF)
        start += 3;
    if (start != buffer)
        memmove_s(buffer, size + 1, start, strlen(start) + 1);

    /* trim trailing white space and line breaks */
    while (got > 0 && (buffer[got - 1] == '\r' || buffer[got - 1] == '\n' || buffer[got - 1] == ' ' || buffer[got - 1] == '\t'))
        buffer[--got] = '\0';

    return buffer;
}

/* ------------------------------------------------------------------------- */
/*                                   HTTP                                     */
/* ------------------------------------------------------------------------- */

/*
 * Sends the body and streams the reply line by line (one JSON object per line).
 * Returns the collected answer (caller frees), NULL when nothing arrived.
 */
static char *PostAndStream(const char *json_body, OllamaChunkFn on_chunk, void *context, OllamaStatus *status)
{
    HINTERNET h_session;
    HINTERNET h_connect;
    HINTERNET h_request;
    char headers[256];
    char buffer[4096];
    char *line = NULL;
    size_t line_len = 0;
    size_t line_cap = 0;
    char *answer = NULL;
    size_t answer_len = 0;
    DWORD got = 0;
    DWORD timeout;
    int read_ok = 1;
    int service_error = 0;

    if (status)
        *status = OLLAMA_ERR_CONNECT;

    h_session = InternetOpenA("CreoOllama", INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (h_session == NULL)
        return NULL;

    /*
     * A local model starts answering only after it loaded and generated the
     * first token, so the default 30 second receive timeout is too short.
     */
    timeout = 10000;
    InternetSetOptionA(h_session, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
    timeout = 30000;
    InternetSetOptionA(h_session, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
    timeout = 300000;
    InternetSetOptionA(h_session, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));

    h_connect = InternetConnectA(h_session, OLLAMA_HOST, OLLAMA_PORT, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (h_connect == NULL)
    {
        InternetCloseHandle(h_session);
        return NULL;
    }

    h_request = HttpOpenRequestA(h_connect, "POST", OLLAMA_API, NULL, NULL, NULL, 0, 0);
    if (h_request == NULL)
    {
        InternetCloseHandle(h_connect);
        InternetCloseHandle(h_session);
        return NULL;
    }

    sprintf_s(headers, sizeof(headers), "Content-Type: application/json\r\nContent-Length: %d\r\n", (int)strlen(json_body));

    if (!HttpSendRequestA(h_request, headers, (DWORD)strlen(headers), (LPVOID)json_body, (DWORD)strlen(json_body)))
    {
        InternetCloseHandle(h_request);
        InternetCloseHandle(h_connect);
        InternetCloseHandle(h_session);
        return NULL;
    }

    if (status)
        *status = OLLAMA_ERR_RESPONSE;

    for (;;)
    {
        char *new_line;
        size_t need;

        if (!InternetReadFile(h_request, buffer, sizeof(buffer), &got))
        {
            read_ok = 0;
            break;
        }
        if (got == 0)
            break;

        /* grow the line buffer and append what just arrived */
        need = line_len + got + 1;
        if (need > line_cap)
        {
            size_t cap = (line_cap == 0) ? 4096 : line_cap;
            while (cap < need)
                cap *= 2;

            new_line = (char *)realloc(line, cap);
            if (new_line == NULL)
            {
                read_ok = 0;
                break;
            }
            line = new_line;
            line_cap = cap;
        }

        memcpy_s(line + line_len, got + 1, buffer, got);
        line_len += got;
        line[line_len] = '\0';

        /* handle every complete line, keep the unfinished tail */
        for (;;)
        {
            char *end = strchr(line, '\n');
            char *content;
            cJSON *json;
            cJSON *message;
            cJSON *error;
            size_t rest;

            if (end == NULL)
                break;

            *end = '\0';
            if (end > line && end[-1] == '\r')
                end[-1] = '\0';

            json = cJSON_Parse(line);
            if (json != NULL)
            {
                message = cJSON_GetObjectItem(json, "message");
                content = NULL;
                if (message != NULL)
                {
                    cJSON *text = cJSON_GetObjectItem(message, "content");
                    if (text != NULL && cJSON_IsString(text) && text->valuestring != NULL)
                        content = text->valuestring;
                }

                if (content != NULL && content[0] != '\0')
                {
                    size_t add = strlen(content);
                    char *grown = (char *)realloc(answer, answer_len + add + 1);

                    if (grown != NULL)
                    {
                        answer = grown;
                        memcpy_s(answer + answer_len, add + 1, content, add);
                        answer_len += add;
                        answer[answer_len] = '\0';

                        if (on_chunk != NULL)
                            on_chunk(context, content);
                    }
                }

                error = cJSON_GetObjectItem(json, "error");
                if (error != NULL && cJSON_IsString(error) && error->valuestring != NULL)
                {
                    size_t add = strlen(error->valuestring);
                    char *grown = (char *)realloc(answer, answer_len + add + 1);

                    if (grown != NULL)
                    {
                        answer = grown;
                        memcpy_s(answer + answer_len, add + 1, error->valuestring, add);
                        answer_len += add;
                        answer[answer_len] = '\0';
                    }
                    service_error = 1;
                }

                cJSON_Delete(json);
            }

            rest = line_len - (size_t)(end - line) - 1;
            memmove_s(line, line_cap, end + 1, rest + 1);
            line_len = rest;

            if (service_error)
                break;
        }

        if (service_error)
            break;
    }

    /* a last line without trailing newline */
    if (!service_error && read_ok && line != NULL && line[0] != '\0')
    {
        cJSON *json = cJSON_Parse(line);

        if (json != NULL)
        {
            cJSON *message = cJSON_GetObjectItem(json, "message");
            cJSON *text = (message != NULL) ? cJSON_GetObjectItem(message, "content") : NULL;

            if (text != NULL && cJSON_IsString(text) && text->valuestring != NULL && text->valuestring[0] != '\0')
            {
                size_t add = strlen(text->valuestring);
                char *grown = (char *)realloc(answer, answer_len + add + 1);

                if (grown != NULL)
                {
                    answer = grown;
                    memcpy_s(answer + answer_len, add + 1, text->valuestring, add);
                    answer_len += add;
                    answer[answer_len] = '\0';

                    if (on_chunk != NULL)
                        on_chunk(context, text->valuestring);
                }
            }

            cJSON_Delete(json);
        }
    }

    free(line);
    InternetCloseHandle(h_request);
    InternetCloseHandle(h_connect);
    InternetCloseHandle(h_session);

    if (status != NULL)
    {
        if (service_error)
            *status = OLLAMA_ERR_SERVICE;
        else if (!read_ok)
            *status = OLLAMA_ERR_CONNECT;
        else if (answer_len == 0)
            *status = OLLAMA_ERR_RESPONSE;
        else
            *status = OLLAMA_OK;
    }

    return answer;
}

/* ------------------------------------------------------------------------- */
/*                                  chat                                      */
/* ------------------------------------------------------------------------- */

/*
 * Request body, same shape as the C# version:
 *   {"model":..., "stream":true,
 *    "messages":[{"role":"system","content":...},{"role":"user","content":...}]}
 */
char *OllamaChatStream(const char *model, const OllamaMessage *messages,
                       int message_count, OllamaChunkFn on_chunk,
                       void *context, OllamaStatus *status)
{
    cJSON *root;
    cJSON *array;
    char *json_body;
    char *answer;
    int i;

    if (status != NULL)
        *status = OLLAMA_ERR_CONNECT;

    if (model == NULL || messages == NULL || message_count <= 0)
        return NULL;

    root = cJSON_CreateObject();
    array = cJSON_CreateArray();
    if (root == NULL || array == NULL)
    {
        cJSON_Delete(root);
        cJSON_Delete(array);
        return NULL;
    }

    cJSON_AddStringToObject(root, "model", model);
    cJSON_AddBoolToObject(root, "stream", 1);

    for (i = 0; i < message_count; i++)
    {
        cJSON *item;

        if (messages[i].role == NULL || messages[i].content == NULL)
            continue;

        item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "role", messages[i].role);
        cJSON_AddStringToObject(item, "content", messages[i].content);
        cJSON_AddItemToArray(array, item);
    }

    cJSON_AddItemToObject(root, "messages", array);

    json_body = cJSON_PrintUnformatted(root);
    if (json_body == NULL)
    {
        cJSON_Delete(root);
        return NULL;
    }

    answer = PostAndStream(json_body, on_chunk, context, status);

    free(json_body);
    cJSON_Delete(root);

    return answer;
}
