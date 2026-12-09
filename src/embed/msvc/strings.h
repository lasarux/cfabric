/* <strings.h> for MSVC, which has its case-insensitive comparisons under other
 * names; meson.build puts this directory on the include path for cl only. */
#ifndef CF_EMBED_MSVC_STRINGS_H
#define CF_EMBED_MSVC_STRINGS_H

#include <string.h>

#define strcasecmp _stricmp
#define strncasecmp _strnicmp

#endif
