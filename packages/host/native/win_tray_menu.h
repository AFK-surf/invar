#pragma once
#include <windows.h>
#include "mini_json.h"

static inline UINT mb_win_tray_menu_flags(const jv *item) {
  if (jbool(item, "separator", 0)) return MF_SEPARATOR;
  return MF_STRING | (jbool(item, "checked", 0) ? MF_CHECKED : MF_UNCHECKED);
}
