#pragma once
#include <resource.h>

inline void UpdateMixedMenu(HMENU menu, int mode) {
  for (int i = 0; i < ::GetMenuItemCount(menu); ++i) {
    HMENU sub = ::GetSubMenu(menu, i);
    if (sub && ::GetMenuItemID(sub, 0) == ID_WEASELTRAY_MIXED_CHINESE) {
      ::CheckMenuRadioItem(sub, ID_WEASELTRAY_MIXED_CHINESE,
                           ID_WEASELTRAY_MIXED_ENGLISH,
                           ID_WEASELTRAY_MIXED_CHINESE + mode, MF_BYCOMMAND);
      return;
    }
  }
}
