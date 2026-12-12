#include "role_size.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  MbRoleSizes kept = {0}, readback = {0};
  MbRoleSize a, b;
  char name[256];
  memset(name, 'a', sizeof name);
  name[255] = 0;
  mb_role_init(&a, name, 0, 0, 0);
  name[254] = 'b';
  mb_role_init(&b, name, 0, 0, 0);
  assert(!mb_role_same(&a, &b));
  assert(mb_role_keep(&kept, &a) < 0);
  a.w = 800, a.h = 600;
  b.w = 32768, b.h = 1;
  assert(mb_role_keep(&kept, &b) < 0);
  assert(mb_role_keep(&kept, &a) == 15);
  for (int i = 0; i < 16; i++) {
    snprintf(name, sizeof name, "../../role/%d", i);
    mb_role_init(&b, name, 0, 0, 0);
    b.w = 500 + i, b.h = 300;
    assert(mb_role_keep(&kept, &b) == 15);
  }
  assert(mb_role_index(&kept, &a) == -1);
  a = kept.sizes[7];
  a.w = 910;
  assert(mb_role_keep(&kept, &a) == 7);
  mb_role_seal(&kept);
  assert(mb_role_load(&readback, &kept) && readback.sizes[0].w == 910);
  kept.sizes[0].w++;
  assert(!mb_role_load(&readback, &kept));
  kept.sizes[0].w = -1;
  mb_role_seal(&kept);
  assert(!mb_role_load(&readback, &kept));
  for (int i = 0; i < 4; i++) {
    mb_role_init(&a, i ? "window" : "", i == 1, i == 2, i == 3);
    assert(!mb_role_set(&a) && !mb_role_same(&a, &a));
  }
  puts("role_size_test: ok");
  return 0;
}
