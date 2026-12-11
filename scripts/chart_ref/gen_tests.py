import json, sys, random
def num(x):
    # (the scripts write -0, NaN and the infinities as text)
    if isinstance(x, str): return float(x)
    return float(x)
def lit(x):
    if isinstance(x, str) and x == '-0': return '-0.0'
    x = num(x)
    if x != x: return '(0.0 / 0.0)'
    if x == float('inf'): return '(1.0 / 0.0)'
    if x == float('-inf'): return '(-1.0 / 0.0)'
    r = repr(float(x))
    if 'e' in r:
        m, e = r.split('e'); 
        if '.' not in m: m += '.0'
        r = m + 'e' + str(int(e))
    elif '.' not in r: r += '.0'
    return r
def arr(xs):
    if len(xs) <= 40: return '[' + ', '.join(lit(x) for x in xs) + ']'
    # (a long run of one value, as rangeStep gives by a step of 0: by runs)
    runs = []
    for x in xs:
        if runs and runs[-1][0] == lit(x): runs[-1][1] += 1
        else: runs.append([lit(x), 1])
    return 'axis_runs([' + ', '.join(f'({v}, {n})' for v, n in runs) + '])'
ticks = json.load(open(sys.argv[1]))
domains = len({(str(c['min']), str(c['max'])) for c in ticks})
bars = json.load(open(sys.argv[2]))
bands = json.load(open(sys.argv[3]))
out = []
out.append('''// recharts 3.8.0's own output, run on Node (scripts/chart_ref): getNiceTickValues and getTickValuesFixedDomain over
// TICK_DOMAINS domains by 0, 1, 2, 3, 5, 6, 7 and 11 ticks, decimals or not, both step modes (the edges among them: past
// 32 bits, past a Double's digits, just short of a power of ten, far, endless, NaN and both zeros), getBarPositions
// over bands, gaps and sizes (a sample of 700 of 9072, and all BAR_EDGES edge cases: overflow, NaN, the infinities),
// and d3-scale's scaleBand (as recharts 3.8.0 carries it) over BAND_CASES ranges and paddings. Every number here is the
// bits Recharts gave: −0 is not +0, NaN is NaN.

///|
/// Whether `a` and `b` are the same numbers, bit for bit (any NaN the same as any other).
fn axis_same(a : Array[Double], b : Array[Double]) -> Bool {
  if a.length() != b.length() {
    return false
  }
  for i in 0..<a.length() {
    if a[i].to_bits() != b[i].to_bits() && !(a[i].is_nan() && b[i].is_nan()) {
      return false
    }
  }
  true
}

///|
/// Runs of one value each, end to end.
fn axis_runs(runs : Array[(Double, Int)]) -> Array[Double] {
  let out : Array[Double] = []
  for r in runs {
    let (v, n) = r
    for _ in 0..<n {
      out.push(v)
    }
  }
  out
}

///|
fn axis_show(a : Array[Double]) -> String {
  let mut s = "["
  for x in a {
    s = s + x.to_string() + ","
  }
  s + "]"
}
''')
cases=[]; thrown=[]
for c in ticks:
    mode = 'NiceTicks::Snap125' if c['mode']=='snap125' else 'NiceTicks::Auto'
    key=(c['min'],c['max'],c['tickCount'],'true' if c['allowDecimals'] else 'false',mode)
    for kind in ('nice', 'fixed'):
        if isinstance(c[kind], str): thrown.append((key, kind))
        else: cases.append((key, kind, c[kind]))
def tuple_lit(key,kind,exp):
    lo,hi,tc,ad,mode=key
    return f'    ({lit(lo)}, {lit(hi)}, {tc}, {ad}, {mode}, {"true" if kind=="nice" else "false"}, {arr(exp)}),'
out.append('test "nice ticks are recharts 3.8.0\'s, bit for bit" {')
out.append('  let cases : Array[(Double, Double, Int, Bool, NiceTicks, Bool, Array[Double])] = [')
for key,kind,exp in cases: out.append(tuple_lit(key,kind,exp))
out.append('  ]')
out.append('''  let mut bad = 0
  let mut msg = ""
  for c in cases {
    let (lo, hi, n, ad, mode, nice, want) = c
    let got = if nice { nice_tick_values(lo, hi, count=n, allow_decimals=ad, mode=mode) } else { tick_values_fixed_domain(lo, hi, count=n, allow_decimals=ad, mode=mode) }
    if !axis_same(got, want) {
      bad = bad + 1
      if bad <= 12 {
        msg = msg + "\\n" + (if nice { "nice " } else { "fixed " }) + "\\{lo}..\\{hi} n=\\{n} decimals=\\{ad}: got \\{axis_show(got)} want \\{axis_show(want)}"
      }
    }
  }
  assert(bad == 0, "\\{bad} of \\{cases.length()} differ from recharts" + msg)
}
''')
out.append('''/// Where recharts 3.8.0 throws (its step widened without end: two ticks either side of 0 never fit; a step or an end
/// decimal.js-light cannot take: past a Double's range, NaN; an endless end with no ticks asked), there are no ticks.
test "no ticks where recharts throws" {''')
out.append('  let cases : Array[(Double, Double, Int, Bool, NiceTicks, Bool)] = [')
for (lo,hi,tc,ad,mode),kind in thrown: out.append(f'    ({lit(lo)}, {lit(hi)}, {tc}, {ad}, {mode}, {"true" if kind=="nice" else "false"}),')
out.append('''  ]
  for c in cases {
    let (lo, hi, n, ad, mode, nice) = c
    let got = if nice { nice_tick_values(lo, hi, count=n, allow_decimals=ad, mode=mode) } else { tick_values_fixed_domain(lo, hi, count=n, allow_decimals=ad, mode=mode) }
    assert(got.length() == 0, "thrown \\{lo}..\\{hi} n=\\{n} nice=\\{nice}: \\{axis_show(got)}")
  }
}
''')
random.seed(7)
sample=[b for b in bars if b['pos'] is not None and not b.get('edge')]
sample=random.sample(sample, 700)
edges=[b for b in bars if b['pos'] is not None and b.get('edge')]
sample=sample+edges
def blen(v):
    if isinstance(v,str) and v.endswith('%'): return f'BandLength::Percent({lit(float(v[:-1]))})'
    return f'BandLength::Points({lit(v)})'
out.append('test "bar slots are recharts 3.8.0\'s" {')
out.append('  let cases : Array[(Double, Int, BandLength, BandLength, Array[Double], Option[Double], Array[Double])] = [')
for b in sample:
    sizes = arr(b['sizes']) if b['sizes'] else '[]'
    # (no maxBarSize: None; one that is no finite number is as none to Recharts)
    maxb = f"Some({lit(b['maxBar'])})" if b['maxBar'] is not None else 'None'
    flat=[x for p in b['pos'] for x in p]
    out.append(f"    ({lit(b['band'])}, {b['n']}, {blen(b['barGap'])}, {blen(b['cat'])}, {sizes}, {maxb}, {arr(flat)}),")
out.append('''  ]
  let mut bad = 0
  let mut msg = ""
  for c in cases {
    let (band, n, gap, cat, sizes, max_bar, want) = c
    let slots = match (sizes.length() > 0, max_bar) {
      (true, None) => bar_slots(band, n, bar_gap=gap, bar_category_gap=cat, sizes=sizes)
      (true, Some(m)) => bar_slots(band, n, bar_gap=gap, bar_category_gap=cat, sizes=sizes, max_bar_size=m)
      (false, None) => bar_slots(band, n, bar_gap=gap, bar_category_gap=cat)
      (false, Some(m)) => bar_slots(band, n, bar_gap=gap, bar_category_gap=cat, max_bar_size=m)
    }
    let got : Array[Double] = []
    for s in slots {
      got.push(s.offset)
      got.push(s.size)
    }
    if !axis_same(got, want) {
      bad = bad + 1
      if bad <= 12 {
        msg = msg + "\\nband=\\{band} n=\\{n}: got \\{axis_show(got)} want \\{axis_show(want)}"
      }
    }
  }
  assert(bad == 0, "\\{bad} of \\{cases.length()} differ from recharts" + msg)
}
''')
out.append('test "bands are d3-scale\'s scaleBand, bit for bit" {')
out.append('  let cases : Array[(Double, Double, Int, Double, Double, Double, Bool, Array[Double], Double)] = [')
for b in bands:
    out.append(f"    ({lit(b['a'])}, {lit(b['b'])}, {b['n']}, {lit(b['pi'])}, {lit(b['po'])}, {lit(b['al'])}, {'true' if b['round'] else 'false'}, {arr(b['starts'])}, {lit(b['bw'])}),")
out.append('''  ]
  let mut bad = 0
  let mut msg = ""
  for c in cases {
    let (a, b, n, pi, po, al, round, want, want_w) = c
    let (got, w) = band_layout(a, b, n, padding_inner=pi, padding_outer=po, align=al, round=round)
    if !axis_same(got, want) || !axis_same([w], [want_w]) {
      bad = bad + 1
      if bad <= 12 {
        msg = msg + "\\n\\{a}..\\{b} n=\\{n} pi=\\{pi} po=\\{po} align=\\{al} round=\\{round}: got \\{axis_show(got)} \\{w} want \\{axis_show(want)} \\{want_w}"
      }
    }
  }
  assert(bad == 0, "\\{bad} of \\{cases.length()} differ from d3" + msg)
}
''')
text = '\n'.join(out)
text = text.replace('TICK_DOMAINS', str(domains)).replace('BAR_EDGES', str(len(edges))).replace('BAND_CASES', str(len(bands)))
print(text)
