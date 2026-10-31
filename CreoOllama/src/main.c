#include "./includes/main.h"
#include "./includes/ollama.h"
#include "./includes/macro.h"

/*
 * NOTE: the PTC makefile defines _WSTDIO_DEFINED, so <stdio.h> does not declare
 * the wide-char functions (swprintf/_snwprintf). Calling swprintf there breaks
 * the argument order and crashes Creo. Do not use it in this file.
 *
 * This file only holds the Creo side (dialog + Pro/TOOLKIT calls). Talking to
 * ollama lives in ollama.c, pulling the macro out of the answer lives in
 * macro.c.  Running the macro is Pro/TOOLKIT, so it stays here.
 *
 * Streaming: the HTTP request runs on a worker thread, the answer is collected
 * into g_text, and this file keeps the dialog alive and refreshed by pumping
 * messages on the main thread.  Pro/TOOLKIT is only ever touched by the main
 * thread.
 *
 * Multi-turn: g_history keeps the conversation while the dialog is open, so
 * every request sends the whole chat again (like _chatHistory in the C#
 * version).  The text area shows the conversation text in g_transcript plus
 * the answer that is still arriving.
 */

/* ------------------------------------------------------------------------- */
/*                              string conversion                             */
/* ------------------------------------------------------------------------- */

static wchar_t *Utf8ToWide(const char *src)
{
    int size;
    wchar_t *dst;

    if (src == NULL)
        return NULL;

    size = MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0);
    if (size <= 0)
        return NULL;

    dst = (wchar_t *)malloc(size * sizeof(wchar_t));
    if (dst == NULL)
        return NULL;

    MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, size);
    return dst;
}

static char *WideToUtf8(const wchar_t *src)
{
    int size;
    char *dst;

    if (src == NULL)
        return NULL;

    size = WideCharToMultiByte(CP_UTF8, 0, src, -1, NULL, 0, NULL, NULL);
    if (size <= 0)
        return NULL;

    dst = (char *)malloc(size);
    if (dst == NULL)
        return NULL;

    WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, size, NULL, NULL);
    return dst;
}

/* duplicate a wide string with our own allocator (free with free()) */
static wchar_t *DupWide(const wchar_t *src)
{
    size_t size;
    wchar_t *dst;

    if (src == NULL)
        return NULL;

    size = wcslen(src) + 1;
    dst = (wchar_t *)malloc(size * sizeof(wchar_t));
    if (dst)
        wcscpy_s(dst, size, src);
    return dst;
}

/* ------------------------------------------------------------------------- */
/*                          localized text from msg file                      */
/* ------------------------------------------------------------------------- */

/*
 * The text lives in text\CreoOllama.txt (UTF-8, Chinese is fine there) and is
 * read at run time. The fallback strings in this file stay ASCII on purpose:
 * this source must not contain non-ASCII bytes (VS2010 reads it as GBK).
 * ProLine holds PRO_LINE_SIZE (81) wide chars, so keep messages short.
 */
static char *MessageUtf8(const char *message_name)
{
    ProLine text;

    text[0] = L'\0';
    ProMessageToBuffer(text, (wchar_t *)MSGFILE, (char *)message_name);

    if (text[0] == L'\0')
        return NULL;

    return WideToUtf8(text);
}

/* message text with an ASCII fallback, caller frees */
static char *MessageOr(const char *message_name, const char *fallback)
{
    char *text = MessageUtf8(message_name);

    if (text == NULL)
        text = _strdup(fallback);

    return text;
}

/* main thread: put UTF-8 text into the result area */
static void ShowText(const char *utf8)
{
    wchar_t *wide;

    wide = Utf8ToWide(utf8 ? utf8 : "");
    if (wide != NULL)
    {
        ProUITextareaValueSet(DIALOGNAME, TEXTAREANAME, wide);
        free(wide);
    }
}

/* ------------------------------------------------------------------------- */
/*                                transcript                                  */
/* ------------------------------------------------------------------------- */

/* everything that is already finished (UTF-8), main thread only */
static char *g_transcript = NULL;
static size_t g_transcript_len = 0;

static void TranscriptAppend(const char *text)
{
    size_t add;
    char *grown;

    if (text == NULL || text[0] == '\0')
        return;

    add = strlen(text);
    grown = (char *)realloc(g_transcript, g_transcript_len + add + 1);
    if (grown == NULL)
        return;

    g_transcript = grown;
    memcpy_s(g_transcript + g_transcript_len, add + 1, text, add);
    g_transcript_len += add;
    g_transcript[g_transcript_len] = '\0';
}

static void TranscriptClear()
{
    free(g_transcript);
    g_transcript = NULL;
    g_transcript_len = 0;
}

/* ------------------------------------------------------------------------- */
/*                             chat history                                   */
/* ------------------------------------------------------------------------- */

typedef struct
{
    char *role;
    char *content;
} ChatEntry;

/* the conversation of the current dialog session, main thread only */
static ChatEntry *g_history = NULL;
static int g_history_count = 0;

static void HistoryAdd(const char *role, const char *content)
{
    ChatEntry *grown;
    char *copy;

    if (role == NULL || content == NULL)
        return;

    grown = (ChatEntry *)realloc(g_history, ((size_t)g_history_count + 1) * sizeof(ChatEntry));
    if (grown == NULL)
        return;

    copy = _strdup(content);
    if (copy == NULL)
        return;

    g_history = grown;
    g_history[g_history_count].role = _strdup(role);
    g_history[g_history_count].content = copy;
    g_history_count++;
}

static void HistoryClear()
{
    int i;

    for (i = 0; i < g_history_count; i++)
    {
        free(g_history[i].role);
        free(g_history[i].content);
    }

    free(g_history);
    g_history = NULL;
    g_history_count = 0;
}

/* ------------------------------------------------------------------------- */
/*                             system prompt file                             */
/* ------------------------------------------------------------------------- */

/* appends "text\" and the prompt file name to "dir" */
static int JoinPath(wchar_t *out, const wchar_t *dir)
{
    size_t dir_len = wcslen(dir);
    size_t need = dir_len + 1 + wcslen(L"text\\") + wcslen(OLLAMA_PROMPT_FILE) + 1;

    if (need > PRO_PATH_SIZE)
        return 0;

    wcscpy_s(out, PRO_PATH_SIZE, dir);
    if (dir_len > 0 && out[dir_len - 1] != L'\\' && out[dir_len - 1] != L'/')
        wcscat_s(out, PRO_PATH_SIZE, L"\\");
    wcscat_s(out, PRO_PATH_SIZE, L"text\\");
    wcscat_s(out, PRO_PATH_SIZE, OLLAMA_PROMPT_FILE);
    return 1;
}

/*
 * ProToolkitApplTextPathGet() returns the directory that CONTAINS "text"
 * (e.g. D:\...\CreoOllama), not the text directory itself.
 */
static char *LoadSystemPrompt()
{
    ProPath base;
    wchar_t path[PRO_PATH_SIZE];

    if (ProToolkitApplTextPathGet(base) != PRO_TK_NO_ERROR)
        return NULL;

    if (!JoinPath(path, base))
        return NULL;

    return OllamaReadTextFile(path);
}

/* ------------------------------------------------------------------------- */
/*                              streaming state                               */
/* ------------------------------------------------------------------------- */

typedef struct
{
    char *model;
    OllamaMessage *messages;
    int count;
} RequestData;

static CRITICAL_SECTION g_lock;
static int g_lock_ready = 0;

static char *g_text = NULL; /* answer collected so far, UTF-8 */
static size_t g_text_len = 0;
static volatile LONG g_done = 0;      /* worker finished */
static volatile LONG g_abandoned = 0; /* dialog closing, stop touching it */
static int g_busy = 0;                /* a request is running */
static OllamaStatus g_status = OLLAMA_OK;

static void FreeRequest(RequestData *req)
{
    int i;

    if (req == NULL)
        return;

    for (i = 0; i < req->count; i++)
    {
        free((void *)req->messages[i].role);
        free((void *)req->messages[i].content);
    }

    free(req->messages);
    free(req->model);
    free(req);
}

static void AddMessage(RequestData *req, const char *role, const char *content)
{
    char *role_copy;
    char *content_copy;

    if (role == NULL || content == NULL)
        return;

    role_copy = _strdup(role);
    content_copy = _strdup(content);
    if (role_copy == NULL || content_copy == NULL)
    {
        free(role_copy);
        free(content_copy);
        return;
    }

    req->messages[req->count].role = role_copy;
    req->messages[req->count].content = content_copy;
    req->count++;
}

/*
 * system prompt + whole history + the new question.
 * req->messages is sized for one more entry than needed, so AddMessage never
 * runs out of room.
 */
static RequestData *BuildRequest(const char *model, const char *prompt, const char *question)
{
    RequestData *req;
    int total;
    int i;

    total = 2 + g_history_count;

    req = (RequestData *)malloc(sizeof(RequestData));
    if (req == NULL)
        return NULL;

    req->count = 0;
    req->model = _strdup(model ? model : "");
    req->messages = (OllamaMessage *)calloc((size_t)total, sizeof(OllamaMessage));

    if (req->model == NULL || req->messages == NULL)
    {
        FreeRequest(req);
        return NULL;
    }

    if (prompt != NULL && prompt[0] != '\0')
        AddMessage(req, "system", prompt);

    for (i = 0; i < g_history_count; i++)
        AddMessage(req, g_history[i].role, g_history[i].content);

    AddMessage(req, "user", question);

    if (req->count == 0)
    {
        FreeRequest(req);
        return NULL;
    }

    return req;
}

/* worker thread: called by ollama.c for every piece of the answer */
static void OnChunk(void *context, const char *chunk)
{
    size_t add;
    char *grown;

    (void)context;

    if (chunk == NULL)
        return;

    add = strlen(chunk);
    if (add == 0)
        return;

    EnterCriticalSection(&g_lock);
    if (!g_abandoned)
    {
        grown = (char *)realloc(g_text, g_text_len + add + 1);
        if (grown != NULL)
        {
            g_text = grown;
            memcpy_s(g_text + g_text_len, add + 1, chunk, add);
            g_text_len += add;
            g_text[g_text_len] = '\0';
        }
    }
    LeaveCriticalSection(&g_lock);
}

/* worker thread: runs one request, owns its strings */
static DWORD WINAPI RequestThread(LPVOID param)
{
    RequestData *req = (RequestData *)param;
    OllamaStatus status = OLLAMA_ERR_CONNECT;
    char *answer;

    answer = OllamaChatStream(req->model, req->messages, req->count, OnChunk, NULL, &status);

    free(answer);
    FreeRequest(req);

    EnterCriticalSection(&g_lock);
    g_status = status;
    if (g_abandoned)
    {
        /* nobody is going to display this any more */
        free(g_text);
        g_text = NULL;
        g_text_len = 0;
        g_busy = 0;
    }
    LeaveCriticalSection(&g_lock);

    InterlockedExchange(&g_done, 1);
    return 0;
}

/* main thread: show the transcript plus the answer that is still arriving */
static void ShowPartial()
{
    char *answer = NULL;
    char *display;
    size_t size;

    EnterCriticalSection(&g_lock);
    if (g_text != NULL)
        answer = _strdup(g_text);
    LeaveCriticalSection(&g_lock);

    size = (g_transcript != NULL ? strlen(g_transcript) : 0) + 8;
    if (answer != NULL)
        size += strlen(answer);

    display = (char *)malloc(size);
    if (display != NULL)
    {
        display[0] = '\0';

        if (g_transcript != NULL)
            strcat_s(display, size, g_transcript);

        if (answer != NULL)
            strcat_s(display, size, answer);

        ShowText(display);
        free(display);
    }

    free(answer);
}

/* main thread: keep the dialog alive while the worker streams */
static void PumpUntilDone()
{
    for (;;)
    {
        MSG msg;

        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        ShowPartial();

        if (g_done || g_abandoned)
            break;

        Sleep(30);
    }
}

static int RunMacro(const char *answer)
{
    char *code;
    char *label;
    char *text;
    char *tail;
    wchar_t *wide;
    ProError status;
    size_t size;
    int ok;

    code = MacroExtract(answer);
    if (code == NULL)
        return 0;

    label = MessageOr("HFIT_MacroResult", "[macro result]");
    TranscriptAppend("\n");
    TranscriptAppend(label);
    TranscriptAppend("\n");
    TranscriptAppend(code);
    TranscriptAppend("\n");
    free(label);

    wide = Utf8ToWide(code);
    free(code);

    status = PRO_TK_BAD_INPUTS;
    if (wide != NULL)
    {
        status = ProMacroLoad(wide);
        if (status == PRO_TK_NO_ERROR)
            (void)ProMacroExecute();
        free(wide);
    }

    ok = (status == PRO_TK_NO_ERROR);
    text = MessageOr(ok ? "HFIT_MacroOk" : "HFIT_MacroFailed", ok ? "macro submitted" : "macro load failed");

    /* "macro submitted" / "macro load failed (TK 5)" */
    size = strlen(text) + 32;
    tail = (char *)malloc(size);
    if (tail != NULL)
    {
        tail[0] = '\0';
        strcat_s(tail, size, text);

        if (!ok)
        {
            char number[32];

            sprintf_s(number, sizeof(number), " (TK %d)", (int)status);
            strcat_s(tail, size, number);
        }

        TranscriptAppend(tail);
        TranscriptAppend("\n");

        /* let the next turn know how it went */
        HistoryAdd("system", tail);
    }

    free(tail);
    free(text);
    return 1;
}

static void OnSend()
{
    ProError status;
    wchar_t *query = NULL;
    wchar_t *model_text = NULL;
    wchar_t *model = NULL;
    char *query_utf8;
    char *model_utf8;
    char *prompt;
    char *label;
    char *answer;
    RequestData *req;
    HANDLE thread;

    if (g_busy)
        return;

    /* get the question (Pro/TOOLKIT memory -> ProWstringFree) */
    status = ProUIInputpanelValueGet(DIALOGNAME, INPUTQUERYNAME, &query);
    if (status != PRO_TK_NO_ERROR || query == NULL || query[0] == L'\0')
    {
        if (query)
            ProWstringFree(query);
        return;
    }

    /* get the model and copy it into our own buffer (freed with free()) */
    status = ProUIInputpanelValueGet(DIALOGNAME, INPUTMODELNAME, &model_text);
    if (status == PRO_TK_NO_ERROR && model_text != NULL && model_text[0] != L'\0')
        model = DupWide(model_text);
    if (model_text)
        ProWstringFree(model_text);
    if (model == NULL)
        model = DupWide(OLLAMA_DEFAULT_MODEL);

    query_utf8 = WideToUtf8(query);
    model_utf8 = WideToUtf8(model);
    ProWstringFree(query);
    free(model);

    if (query_utf8 == NULL)
        query_utf8 = _strdup("");
    if (model_utf8 == NULL)
        model_utf8 = _strdup("qwen2.5-coder:latest");

    prompt = LoadSystemPrompt();

    /* system prompt + whole history + the new question */
    req = BuildRequest(model_utf8, prompt, query_utf8);
    free(prompt);
    if (req == NULL)
    {
        free(query_utf8);
        free(model_utf8);
        return;
    }

    /* reset the streaming state */
    EnterCriticalSection(&g_lock);
    free(g_text);
    g_text = NULL;
    g_text_len = 0;
    g_status = OLLAMA_OK;
    LeaveCriticalSection(&g_lock);

    InterlockedExchange(&g_done, 0);
    InterlockedExchange(&g_abandoned, 0);
    g_busy = 1;

    /* transcript: the question, then the AI label, the answer follows */
    HistoryAdd("user", query_utf8);

    if (g_transcript_len > 0)
        TranscriptAppend("\n\n");
    label = MessageOr("HFIT_UserLabel", "User: ");
    TranscriptAppend(label);
    free(label);
    TranscriptAppend(query_utf8);
    TranscriptAppend("\n");
    label = MessageOr("HFIT_AiLabel", "AI: ");
    TranscriptAppend(label);
    free(label);

    free(query_utf8);
    free(model_utf8);

    ShowText(g_transcript);

    thread = CreateThread(NULL, 0, RequestThread, req, 0, NULL);
    if (thread == NULL)
    {
        FreeRequest(req);
        g_busy = 0;
        label = MessageOr("HFIT_OllamaConnFailed", "cannot start the request thread");
        TranscriptAppend("\n");
        TranscriptAppend(label);
        free(label);
        ShowText(g_transcript);
        goto done;
    }
    CloseHandle(thread);

    PumpUntilDone();

    if (g_abandoned)
        goto done;

    /* take over the answer */
    EnterCriticalSection(&g_lock);
    answer = g_text;
    g_text = NULL;
    g_text_len = 0;
    LeaveCriticalSection(&g_lock);

    if (answer != NULL && answer[0] != '\0')
    {
        HistoryAdd("assistant", answer);
        TranscriptAppend(answer);
        TranscriptAppend("\n");

        if (!RunMacro(answer) && strstr(answer, "\xE6\x97\xA0\xE6\xB3\x95\xE7\x94\x9F\xE6\x88\x90") != NULL)
        {
            label = MessageOr("HFIT_NoMacro", "[no usable macro]");
            TranscriptAppend("\n");
            TranscriptAppend(label);
            TranscriptAppend("\n");
            free(label);
        }
    }
    else
    {
        label = MessageOr(g_status == OLLAMA_ERR_CONNECT ? "HFIT_OllamaConnFailed" : "HFIT_OllamaBadResponse", "cannot reach the local ollama service");
        TranscriptAppend(label);
        free(label);
        TranscriptAppend("\n");
    }

    free(answer);

    ShowText(g_transcript);
    g_busy = 0;

done:;
}

static void OnCancel()
{
    if (g_busy)
    {
        InterlockedExchange(&g_abandoned, 1);

        EnterCriticalSection(&g_lock);
        free(g_text);
        g_text = NULL;
        g_text_len = 0;
        LeaveCriticalSection(&g_lock);
    }

    ProUIDialogExit(DIALOGNAME, 0);
}

static uiCmdAccessState AccessDefault(uiCmdAccessMode access_mode)
{
    return ACCESS_AVAILABLE;
}

void ShowOllama()
{
    ProError status;

    if (g_busy)
        return;

    /* every dialog session starts a new conversation */
    HistoryClear();
    TranscriptClear();

    status = ProUIDialogCreate(DIALOGNAME, DIALOGNAME);
    if (status != PRO_TK_NO_ERROR)
        return;

    ProUIPushbuttonActivateActionSet(DIALOGNAME, SENDNAME, (ProUIAction)OnSend, NULL);
    ProUIPushbuttonActivateActionSet(DIALOGNAME, CANCELNAME, (ProUIAction)OnCancel, NULL);

    ProUIInputpanelValueSet(DIALOGNAME, INPUTMODELNAME, OLLAMA_DEFAULT_MODEL);

    ProUIDialogActivate(DIALOGNAME, NULL);
    ProUIDialogDestroy(DIALOGNAME);
}

int user_initialize()
{
    ProError status;
    uiCmdCmdId HFIT_ShowOllamaID;

    if (!g_lock_ready)
    {
        InitializeCriticalSection(&g_lock);
        g_lock_ready = 1;
    }

    status = ProMenubarMenuAdd("HFIT_Mainmenu", "HFIT_Mainmenu", "About", PRO_B_TRUE, MSGFILE);

    status = ProCmdActionAdd("HFIT_ShowOllama_Act", (uiCmdCmdActFn)ShowOllama, uiProeImmediate, AccessDefault, PRO_B_TRUE, PRO_B_TRUE, &HFIT_ShowOllamaID);
    status = ProMenubarmenuPushbuttonAdd("HFIT_Mainmenu", "HFIT_ShowOllamamenu", "HFIT_ShowOllamamenu", "HFIT_ShowOllamamenutips", NULL, PRO_B_TRUE, HFIT_ShowOllamaID, MSGFILE);

    return PRO_TK_NO_ERROR;
}

void user_terminate()
{
}
