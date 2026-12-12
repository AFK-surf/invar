# Reference steps for `headless_core`'s column model

`packages/headless_core/src/table_columns_test.pion` follows TanStack Table 8.21.3 step by step. To print its steps again
(Node 20 or later), in an empty directory of its own:

```sh
npm install --ignore-scripts @tanstack/table-core@8.21.3
node <invar>/scripts/table_ref/tanstack.cjs "$PWD"
```

## Intentional differences from TanStack Table 8.21.3

1. **Columns with no `filter` (`amount`)**: writing a filter value on a column whose `filter` is `None` filters nothing (TanStack filters by it with its auto `filterFn`).
2. **Idempotent same-value filter writes**: writing the same effective filter value again keeps the current page (`model.page()` is only reset when the effective filter state actually changes, whereas TanStack resets `pageIndex` even on a no-op same-value write).
