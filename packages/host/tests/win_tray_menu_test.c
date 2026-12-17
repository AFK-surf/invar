// Read the popup state back from Win32 for each form of the menu item's checked field.
#include <stdio.h>
#include "win_tray_menu.h"

int main(void) {
  const char *json = "[{\"checked\":true},{\"checked\":false},{},{\"checked\":1},{\"separator\":true,\"checked\":true}]";
  jv items;
  if (!jparse(&json, &items, 0)) return 1;
  HMENU menu = CreatePopupMenu();
  int failed = !menu;
  for (int i = 0; menu && i < items.n; i++) {
    UINT flags = mb_win_tray_menu_flags(&items.at[i]);
    if (!AppendMenuW(menu, flags, (UINT_PTR)(i + 1), L"Action")) failed = 1;
    UINT state = GetMenuState(menu, (UINT)i, MF_BYPOSITION);
    if (state == (UINT)-1 || !!(state & MF_CHECKED) != (i == 0) || !!(state & MF_SEPARATOR) != (i == 4)) {
      fprintf(stderr, "unexpected tray item %d state 0x%x\n", i, state);
      failed = 1;
    }
  }
  if (menu) DestroyMenu(menu);
  jv_free(&items);
  return failed;
}
