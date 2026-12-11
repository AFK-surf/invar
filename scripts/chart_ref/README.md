# Reference values for `headless_core`'s chart axes

`packages/headless_core/src/chart_axis_recharts_data_test.pion`, `chart_axis_js_text_data_test.pion` and
`chart_axis_recharts_bars_test.pion` hold recharts 3.8.0's own output (and Node's own text for numbers). To take them
again (Node 20 or later), in an empty directory of its own:

```sh
npm install --ignore-scripts recharts@3.8.0 react@19.2.0 react-dom@19.2.0 jsdom@26.1.0
mkdir -p rc && tar -xzf "$(npm pack recharts@3.8.0)" -C rc   # its lib/, for getNiceTickValues
npm install --prefix rc --ignore-scripts decimal.js-light@2.5.1
node <invar>/scripts/chart_ref/ticks.js "$PWD/rc" > ticks.json   # nice ticks: 72 domains × counts × decimals × modes
node <invar>/scripts/chart_ref/barpos.cjs "$PWD" > barpos.json   # getBarPositions over bands, gaps and sizes
node <invar>/scripts/chart_ref/band.cjs "$PWD" > band.json       # d3's scaleBand as recharts carries it
node <invar>/scripts/chart_ref/bars.cjs "$PWD" > bars.jsonl      # the docs' BarChart drawn in jsdom
node <invar>/scripts/chart_ref/js_text.js "$PWD/rc" > js_text.json  # String(x); ticks over narrow domains
node <invar>/scripts/chart_ref/scale.cjs "$PWD"                   # recharts' d3 scaleLinear, chart_axis_test.pion
python3 <invar>/scripts/chart_ref/gen_text_tests.py js_text.json \
  > <invar>/packages/headless_core/src/chart_axis_js_text_data_test.pion
python3 <invar>/scripts/chart_ref/gen_tests.py ticks.json barpos.json band.json \
  > <invar>/packages/headless_core/src/chart_axis_recharts_data_test.pion
pionc fmt <invar>/packages/headless_core/src/chart_axis_recharts_data_test.pion \
  <invar>/packages/headless_core/src/chart_axis_js_text_data_test.pion
```

`bars.jsonl`'s rectangles (each number as the SVG writes it) go into `chart_axis_recharts_bars_test.pion` as text, compared character for character (three charts).
