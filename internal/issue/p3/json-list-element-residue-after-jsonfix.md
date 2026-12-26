# json-list-element-residue-after-jsonfix

Residue of box 19 JSONFIX (9e1e9910c, landed 2026-12-06; closed p2 fromjson-missing-nested-field-crashes and two p3 JSON files),
from the Opus r6 review and the JSONFIX report. Item 1 needs a ruling: skipping flips the JSONFIX leg fromJson_wrongkind_list_elem
(Test/test_reflect.cb, asserts the default-struct insert). Pre-existing, not filed: scalar char/long/ulong FIELDS never fill from JSON. Items 2-4 are pre-existing; item 1 is the asymmetry left by the r6 skip rule.

- Type: silent wrong value / missing element fill in JsonBuilder.fromJson / XmlBuilder.fromXml
- Severity: LOW

1. `list<struct>` with a non-object element inserts a default struct instead of skipping it: `"lin":[{"v":4},5,{"v":6}]`
   gives 3 entries `4 0 6`. Scalar lists skip a non-fitting element (main-session ruling during JSONFIX r6), so this is
   asymmetric.
2. CLOSED (Box 19 JSONLIST e00e61cbb, landed 2026-12-06; integer list elements now detected by resolved type). Was: `list<enum>` (e.g. `list<Col : u8>`), `list<char>`, `list<long>` and `list<ulong>` are never filled: count 0 on JSON and XML.
   The element-set code has no enum / char / long branch.
3. `list<float>` `[1e40]` stores `inf` (double narrowed to float); same as the scalar float field path.
4. `fromJson` of a struct with a `dictionary` field is refused by the pointer-field rule ("cannot fill pointer field '_keys'");
   master crashed the compiler (139) on that shape.

```cflat
import "cruntime.cb";
import "json.cb";
import "list.cb";
enum Col : u8 { CA = 1, CB = 2 };
struct In { int v = 0; };
struct L { list<float> lf = default; list<Col> lc = default; list<In> lin = default; int k = 5; };
extern int main() {
    L x = JsonBuilder.fromJson<L>("{\"lf\":[1,1e40,2.5],\"lc\":[1,2],\"lin\":[{\"v\":4},5,{\"v\":6}],\"k\":null}");
    printf("lf=%d:", x.lf.count()); for (int i = 0; i < x.lf.count(); i++) printf(" %g", (double)x.lf.get(i));
    printf(" lc=%d lin=%d:", x.lc.count(), x.lin.count());
    for (int i = 0; i < x.lin.count(); i++) printf(" %d", x.lin.get(i).v);
    printf(" k=%d\n", x.k);
    return 0;
}
```
master e00e61cbb: `lf=3: 1 inf 2.5 lc=0 lin=3: 4 0 6 k=5`. Expected (per the scalar skip rule): `lc=2`, `lin=2: 4 6`;
`1e40` into float is a separate decision (skip vs inf).
Full probe (all list kinds, JSON + XML): scratch/repro_keep/jsonfix/scratch/jsonfix_review6/m1.cb.

## Rulings 2026-12-16 (items 1 and 3)

RULED 2026-12-16 (Fable, delegated by the maintainer; SPIKE - 8 pinned legs skip, 1 inserts; veto open), item 1: a `list<struct>`
element that is not a JSON object (a number, string, array or `null`) is SKIPPED, like a non-fitting element of every other list
kind; the list never holds an element the document did not supply. Rejected: the default-struct insert (keeps positions, but a
fabricated element cannot be told from a real default one, and it is the only list kind that does it). Test consequence: leg
`fromJson_wrongkind_list_elem` (Test/test_reflect.cb, document `[1, {"a": 2}, null]`) flips from 32 (count 3) to count 1 with
`lin[0].a == 2`; the repro above prints `lin=2: 4 6`. Same rule for fromXml. NOT decided: an error channel for skipped elements.

RULED 2026-12-16 (Fable, delegated by the maintainer; DEFAULT - one rule for "does not fit", the integer one; veto open), item
3: a FINITE number whose value is outside the finite range of a `float` target does not fit: the list element is skipped and a
scalar field keeps its default, exactly as an out-of-range integer does (legs fromJson_list_int_skip / fromJson_list_i64_skip).
Rejected: storing `inf` (a finite document value silently becomes a non-finite one). Precision loss stays accepted (`0.1`).
Test consequence: the repro prints `lf=2: 1 2.5`; a `float` field given `1e40` keeps its default. XML `INF` / `NaN` spellings
still read as those values. NOT decided: a literal that overflows `double` itself (`1e400`).

Measured 2026-12-16: pinned skip legs in Test/test_reflect.cb 1066-1084 (fromJson_list_i64_skip, _int_skip, _u64_skip,
_bool_string_skip, _nested_skip, fromXml_list_skip, fromJson_list_enum_char_long_skip, fromJson_list_ulong_struct_skip); the
one insert leg is line 1010. Wrong-kind scalar FIELDS already keep their default (fromJson_wrongkind_scalar, line 1019).
