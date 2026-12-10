#ifndef CF_PKGCONFIG_H
#define CF_PKGCONFIG_H

#include <stdbool.h>
#include <stddef.h>

typedef struct CfPkgConfig CfPkgConfig;

enum CfPkgOutputs { CF_PKG_CFLAGS = 1u, CF_PKG_LIBS = 2u, CF_PKG_STATIC = 4u };

CfPkgConfig *cf_pkg_config_new(void);
void cf_pkg_config_free(CfPkgConfig *config);
void cf_pkg_config_add(CfPkgConfig *config, const char *package);
void cf_pkg_config_allow_missing(CfPkgConfig *config, const char *package);
void cf_pkg_config_resolve(CfPkgConfig *config);
bool cf_pkg_config_query(CfPkgConfig *config, const char *packages, unsigned outputs);
void cf_pkg_config_load(const CfPkgConfig *config);
bool cf_pkg_config_has(const CfPkgConfig *config, const char *package);
char *const *cf_pkg_config_cflags(const CfPkgConfig *config, size_t *count);
char *const *cf_pkg_config_requests(const CfPkgConfig *config, size_t *count);
char *const *cf_pkg_config_libs(const CfPkgConfig *config, size_t *count);

#endif
