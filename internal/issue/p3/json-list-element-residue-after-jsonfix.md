# json-list-element-residue-after-jsonfix

Residue of box 19 JSONFIX (9e1e9910c). Closed: items 1 and 3 (a `list<struct>` element that is not an object and a finite number
outside `float`'s range are skipped, ruled 2026-12-24, RULLIB d6465c93a) and item 2 (JSONLIST e00e61cbb). Open: item 4.

- Type: valid shape refused
- Severity: LOW

4. `fromJson` of a struct with a `dictionary` field is refused by the pointer-field rule ("cannot fill pointer field '_keys'").

```cflat
import "cruntime.cb"; import "json.cb"; import "dictionary.cb";
struct L { dictionary<string, int> d = default; int k = 5; };
extern int main() { L x = JsonBuilder.fromJson<L>("{\"d\":{\"a\":1},\"k\":7}"); printf("%d\n", x.k); return 0; }
```

Not decided: a literal that overflows `double` itself (`1e400`, reads as inf); an error channel for skipped elements.
