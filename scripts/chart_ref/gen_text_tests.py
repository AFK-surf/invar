# Writes packages/headless_core/src/chart_axis_js_text_data_test.pion from js_text.js's JSON (README.md).
import json, sys

d = json.load(open(sys.argv[1]))
b = lambda h: f'0x{h}L'
out = ['''// JavaScript's own text for 2819 numbers (`String(x)` on Node: the subnormals from the smallest up, and bit patterns
// round powers of two and of ten), and recharts 3.8.0's ticks over 180 domains a few bits wide, by 3, 5 and 7 ticks
// (scripts/chart_ref/js_text.js). Every number here is its 64 bits.

///|
/// A Double's text is JavaScript's: its shortest digits that read back, the nearer of two as short (`2^-24` is
/// "5.960464477539063e-8", not its longer "5.9604644775390625e-8"), as a decimal is made from it.
test "a number's text is JavaScript's" {
  let cases : Array[(Int64, String)] = [''']
for h, s in d['text']:
    out.append(f'    ({b(h)}, "{s}"),')
out.append('''  ]
  let mut bad = 0
  let mut msg = ""
  for c in cases {
    let (bits, want) = c
    let got = js_text(Double::from_bits(bits))
    if got != want {
      bad = bad + 1
      if bad <= 5 {
        msg = msg + "\\n\\{bits}: \\{got} vs JavaScript's \\{want}"
      }
    }
  }
  assert(bad == 0, "\\{bad} of \\{cases.length()} differ\\{msg}")
}

///|
/// Domains a few bits wide, where a Double's longer text would make other decimals (and so other ticks) than
/// JavaScript's: the ticks are recharts's, bit for bit.
test "ticks over domains a few bits wide are recharts's" {
  let cases : Array[(Int64, Int64, Int, Array[Int64], Array[Int64])] = [''')
arr = lambda xs: '[' + ', '.join(b(x) for x in xs) + ']'
for c in d['ticks']:
    out.append(f'    ({b(c["lo"])}, {b(c["hi"])}, {c["count"]}, {arr(c["nice"])}, {arr(c["fixed"])}),')
out.append('''  ]
  let mut bad = 0
  let mut msg = ""
  for c in cases {
    let (lo_bits, hi_bits, count, nice, fixed) = c
    let lo = Double::from_bits(lo_bits)
    let hi = Double::from_bits(hi_bits)
    let want_nice = text_doubles(nice)
    let want_fixed = text_doubles(fixed)
    let got_nice = nice_tick_values(lo, hi, count~)
    let got_fixed = tick_values_fixed_domain(lo, hi, count~)
    if !axis_same(got_nice, want_nice) || !axis_same(got_fixed, want_fixed) {
      bad = bad + 1
      if bad <= 3 {
        msg = msg + "\\n[\\{lo}, \\{hi}] by \\{count}: \\{axis_show(got_nice)} / \\{axis_show(got_fixed)} vs recharts " +
          "\\{axis_show(want_nice)} / \\{axis_show(want_fixed)}"
      }
    }
  }
  assert(bad == 0, "\\{bad} of \\{cases.length()} differ\\{msg}")
}

///|
/// The Doubles these bits are.
fn text_doubles(bits : Array[Int64]) -> Array[Double] {
  let out : Array[Double] = []
  for x in bits {
    out.push(Double::from_bits(x))
  }
  out
}''')
print('\n'.join(out))
