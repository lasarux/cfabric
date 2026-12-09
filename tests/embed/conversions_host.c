/* Host side of the conversion checks: the expected results, as the host
 * compiler folds them. */
#include "conversions.h"

#ifdef _MSC_VER
/* MSVC warns of overflow when it converts to long long's minimum. */
#pragma warning(disable : 4056)
#endif

CONV_PAIRS(CONV_TABLES, host_)
