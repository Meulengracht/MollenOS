/*
 *     STRING
 *     Copying
 */

#include <string.h>

char* stpcpy(char *to, const char *from)
{
	while ((*to++ = *from++) != '\0') {
        // empty       
    }
	return to - 1;
}
