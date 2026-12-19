#ifndef CWIST_ZOD_INTERNAL_H
#define CWIST_ZOD_INTERNAL_H

#include <cwist/core/utils/zod.h>

cwist_zod_result_t cwist_zod_validate_strict(const cJSON *json, const cwist_schema_t *schema);

#endif
