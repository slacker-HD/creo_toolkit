#ifndef __MACRO_H__
#define __MACRO_H__

/*
 * Creo trail macro helper.  Extracts the macro block out of an answer and
 * normalises it into the single command string ProMacroLoad() expects.
 *
 * Pure C, no Pro/TOOLKIT calls, so it can be tested outside Creo.
 */

/*
 * Extracts the first ```macro block (```trail and ```creo are accepted too).
 * Returns malloc'ed UTF-8 text, caller frees; NULL when the answer has no
 * block.
 *
 * Line breaks become spaces and a trailing ';' is added when missing, because
 * ProMacroLoad() takes one string of "~ Command `...`;" commands.
 */
char *MacroExtract(const char *answer);

#endif
