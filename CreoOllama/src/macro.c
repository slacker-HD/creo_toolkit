#include <stdlib.h>
#include <string.h>

#include "macro.h"

/* ------------------------------------------------------------------------- */
/*                              normalisation                                */
/* ------------------------------------------------------------------------- */

/*
 * Turns the text between start and stop into the single command string
 * ProMacroLoad() expects: one line, blanks collapsed, trailing ';' added.
 * Returns NULL when nothing usable is left.
 */
static char *Normalize(const char *start, const char *stop)
{
    size_t len;
    size_t i;
    size_t out;
    char *code;

    if (start == NULL || stop == NULL || stop <= start)
        return NULL;

    len = (size_t)(stop - start);

    /* room for the text plus a possible ';' and the terminator */
    code = (char *)malloc(len + 2);
    if (code == NULL)
        return NULL;

    out = 0;
    for (i = 0; i < len; i++)
    {
        char c = start[i];

        if (c == '\r' || c == '\n' || c == '\t')
            c = ' ';

        /* keep it tidy: skip repeated blanks */
        if (c == ' ' && out > 0 && code[out - 1] == ' ')
            continue;

        code[out++] = c;
    }

    /* leading blanks are not interesting either */
    while (out > 0 && code[0] == ' ')
    {
        memmove(code, code + 1, out);
        out--;
    }

    while (out > 0 && code[out - 1] == ' ')
        out--;

    if (out == 0)
    {
        free(code);
        return NULL;
    }

    if (code[out - 1] != ';')
        code[out++] = ';';

    code[out] = '\0';
    return code;
}

/* ```macro, ```trail, ```creo - the model is told to use the first one */
static int IsMacroTag(const char *tag)
{
    if (_strnicmp(tag, "macro", 5) == 0)
        return 1;
    if (_strnicmp(tag, "trail", 5) == 0)
        return 1;
    if (_strnicmp(tag, "creo", 4) == 0)
        return 1;
    return 0;
}

/* a macro always quotes a command or a UI element: ~ Command `X`; */
static int LooksLikeMacro(const char *start, const char *stop)
{
    return strchr(start, '~') != NULL &&
           strchr(start, '`') != NULL &&
           (stop == NULL || strchr(start, '~') < stop);
}

char *MacroExtract(const char *answer)
{
    const char *scan;

    if (answer == NULL)
        return NULL;

    /* 1. the answer follows the prompt and uses a fenced block */
    scan = answer;
    for (;;)
    {
        const char *fence;
        const char *start;
        const char *end;

        fence = strstr(scan, "```");
        if (fence == NULL)
            break;

        scan = fence + 3;

        /* the code starts on the line after the fence line */
        start = strchr(scan, '\n');
        if (start == NULL)
            break;
        start++;

        end = strstr(start, "```");
        if (end == NULL)
            break;

        /* ```macro / ```trail / ```creo, or any fence that holds commands */
        if (IsMacroTag(scan) || LooksLikeMacro(start, end))
            return Normalize(start, end);

        /* some other block (```vbs, ```json...): keep looking behind it */
        scan = end + 3;
    }

    /*
     * 2. no fenced block: models often just print the commands.  Accept the
     *    answer when it looks like a macro, i.e. it has a "~ ... `" item.
     */
    scan = strchr(answer, '~');
    if (scan != NULL && strchr(scan, '`') != NULL && strstr(scan, ";") != NULL)
        return Normalize(scan, answer + strlen(answer));

    return NULL;
}
