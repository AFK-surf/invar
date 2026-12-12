// TanStack Table 8.21.3's column visibility and column filters on the shadcn data table's columns and rows, step by step.
const path = require('path');
const T = require(path.join(process.argv[2], 'node_modules/@tanstack/table-core'));
const data = [
  { id: 'm5gr84i9', amount: 316, status: 'success', email: 'ken99@example.com' },
  { id: '3u1reuv4', amount: 242, status: 'success', email: 'Abe45@example.com' },
  { id: 'derv1ws0', amount: 837, status: 'processing', email: 'Monserrat44@example.com' },
  { id: '5kma53ae', amount: 874, status: 'success', email: 'Silas22@example.com' },
  { id: 'bhqecj4p', amount: 721, status: 'failed', email: 'carmella@example.com' },
];
const columns = [
  { id: 'select', enableHiding: false, enableColumnFilter: false },
  { accessorKey: 'status', filterFn: 'equalsString' },
  { accessorKey: 'email', filterFn: 'includesString' },
  { accessorKey: 'amount', enableColumnFilter: false },
  { id: 'actions', enableHiding: false, enableColumnFilter: false },
];
let state = { columnVisibility: {}, columnFilters: [], rowSelection: {}, pagination: { pageIndex: 0, pageSize: 2 }, sorting: [] };
const table = T.createTable({
  data, columns, getRowId: (r) => r.id, state, onStateChange: (u) => { state = typeof u === 'function' ? u(state) : u; table.setOptions((o) => ({ ...o, state })); },
  getCoreRowModel: T.getCoreRowModel(), getFilteredRowModel: T.getFilteredRowModel(), getPaginationRowModel: T.getPaginationRowModel(),
  renderFallbackValue: null,
});
table.setOptions((o) => ({ ...o, state }));
const snap = (step) => ({
  step,
  visible: table.getVisibleLeafColumns().map((c) => c.id),
  all_visible: table.getIsAllColumnsVisible(), some_visible: table.getIsSomeColumnsVisible(),
  filters: state.columnFilters.map((f) => [f.id, String(f.value)]),
  shown: table.getFilteredRowModel().rows.map((r) => r.id),
  page: state.pagination.pageIndex,
  selected_shown: table.getFilteredSelectedRowModel().rows.length,
  selected: Object.keys(state.rowSelection).filter((k) => state.rowSelection[k]).length,
});
const tick = () => new Promise((r) => setImmediate(r));
const col = (id) => table.getColumn(id);
(async () => {
  table.getFilteredRowModel();
  await tick();
  const out = [snap('start')];
  const go = async (name, f) => {
    f();
    table.getFilteredRowModel();
    await tick();
    out.push(snap(name));
  };
  await go('page 2', () => table.setPageIndex(1));
  await go('select ken, abe, carmella', () => { table.getRow('m5gr84i9').toggleSelected(true); table.getRow('3u1reuv4').toggleSelected(true); table.getRow('bhqecj4p').toggleSelected(true); });
  await go('email "A"', () => col('email').setFilterValue('A'));
  await go('page 2 after email "A"', () => table.setPageIndex(1));
  await go('email "A" again (same value)', () => col('email').setFilterValue('A'));
  await go('email "AbE"', () => col('email').setFilterValue('AbE'));
  await go('status "SUCCESS"', () => col('status').setFilterValue('SUCCESS'));
  await go('email ""', () => col('email').setFilterValue(''));
  await go('amount "316" (no filter)', () => { try { col('amount').setFilterValue('316'); } catch (e) {} });
  await go('status ""', () => col('status').setFilterValue(''));
  await go('hide email', () => col('email').toggleVisibility(false));
  await go('hide select (cannot)', () => col('select').toggleVisibility(false));
  await go('hide status', () => col('status').toggleVisibility(false));
  await go('hide amount', () => col('amount').toggleVisibility(false));
  await go('show all', () => table.toggleAllColumnsVisible(true));
  await go('hide all', () => table.toggleAllColumnsVisible(false));
  await go('show email', () => col('email').toggleVisibility(true));
  console.log(JSON.stringify(out, null, 0));
})();
