// sys/system_properties.h as far as android_host.c uses it, for its tests on a desktop (android_image_test.c).
#pragma once
#define PROP_VALUE_MAX 92
typedef struct prop_info prop_info;
const prop_info *__system_property_find(const char *name);
int __system_property_read(const prop_info *pi, char *name, char *value);
int __system_property_get(const char *name, char *value);
