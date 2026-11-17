#pragma once

/* Extra physical-key interpretations of the ORIGINAL UTF-8 search query.
 * No input replacement, keyboard switching or transliteration. Rebuild once
 * per edit, never per registry row. The browser owns this one query. */
void CBQ_Build(const char *text);
void CBQ_Clear(void);
int CBQ_Count(void);
const char *CBQ_At(int index);
