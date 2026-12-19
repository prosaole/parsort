# parsort

## Quick start

```sh
make            # build (CMake, Release) -> ./parsort
make test       # full differential test vs. GNU sort (C, C.UTF-8 + installed da_DK/en_US UTF-8)
make test-quick # faster subset
make upload     # make debug-info + push the tarball to branch debug-uploads
make bench      # benchmark (default 50 MB; BENCH_MB=500, MEM=64M forces -S 64M on both) -> bench-results.csv
```

`parsort` skal blive et sorteringsværktøj, der giver samme output som GNU `sort`, byte for byte,
men som skalerer med antallet af CPU'er uden en seriel slut-merge. Hele planen står i
[docs/plan-parsort.md](docs/plan-parsort.md).

## Status

| Del | Status |
|---|---|
| M0: GNU sort-semantik (port af `compare()`/`keycompare()`, `begfield`/`limfield`, `-k -t -n -g -h -M -V -R -f -d -i -b -r -s -u -z -c -C -o -m`, `+POS`-syntaks, `--files0-from`, `--sort=`, sidste-instans-sammenligning, locale via `strcoll`/`xmemcoll0`) | **færdig, grøn** |
| Byte-eksakt differentialtest mod GNU sort (fuzzing og målrettede tests) | **færdig, grøn** |
| M1 (parallel I/O): parallel `pread` og linjeopdeling, stabil parallel sortering (multiway mergesort med eksakt, stabil opdeling og uden seriel slut-merge), output samlet parallelt og skrevet sekventielt | **færdig, grøn** |
| M2: PSS/tlx-motor (Bingmanns pS5 og sekventiel string radix/mkqs fra tlx) med zero-copy i C-locale og normaliserede, memcmp-sortérbare nøgler for `-k -t -n -g -h -M -f -d -i -b -r -s -u` og locale (`strxfrm`); komparatortilstand som fallback (`-V`, `-R`, NUL i locale-nøgler) | **færdig, grøn** |
| Ekstern sortering (bucket-filer, `-T`, `--compress-program`) | ikke påbegyndt |

### Motorer (vælges automatisk; `PARSORT_VERBOSE=1` viser valget og tid pr. fase)

| Motor | Bruges når | Hvordan |
|---|---|---|
| `zero-copy` | C/POSIX-locale, ingen `-k` og ingen NUL i linjerne | Linjerne i inputbufferen er allerede C-strenge; tlx/PSS sorterer pointerne direkte |
| `keys` | alle andre tilfælde, der kan kodes | Hver linje får en NUL-fri nøgle, der kan sorteres med `memcmp` (`src/keyenc.cpp`); nøglerne sorteres med tlx/PSS; input-indekset bagerst giver stabil rækkefølge |
| `compare` | `-V`, `-R`, NUL i nøgler med locale-sortering, eller når glibcs `strxfrm` og `strcoll` er uenige | Stabil parallel multiway mergesort med den porterede GNU-`compare()` |

Strengsortering med flere tråde bruger pS5 (`tlx::sort_strings_parallel`). Alternativet er at
sortere P runs med den sekventielle tlx-sortering og derefter lave en parallel multiway merge
(`PARSORT_PSS=runs`); det tabte på zipf- og url-data.
Valget kan overstyres med `PARSORT_PSS=ps5|runs` og motoren med `PARSORT_ENGINE=keys|compare`
(til test).

I rigtige locales (fx en_US, da_DK) kan glibcs `strxfrm()` og `strcoll()` sortere forskelligt,
fx `12,-nan` mod `12nan`. GNU sort bruger `strcoll`. Derfor kontrollerer parsort resultatet
parallelt med `strcoll`, og ved uenighed sorteres der om i komparatortilstand. Resultatet er
altid GNU-identisk; kun hastigheden falder i de tilfælde.

Kendte afvigelser fra GNU sort:

* `--debug` er ikke implementeret og giver exit 2.
* `-R` bruger et andet hash end GNU (MD5), så den tilfældige rækkefølge er en anden. Garantierne er de samme: lige nøgler grupperes, og resultatet er deterministisk med `--random-source`.
* `-m` sorterer i stedet for at merge. Resultatet er identisk, når input er sorteret, som `-m` forudsætter.
* `-S`, `-T`, `--compress-program` og `--batch-size` accepteres, men alt sorteres foreløbig i RAM, så tmp-filer bruges ikke endnu.
* Fejltekster begynder med `parsort:` og ikke `sort:`.
* Hastighed (2 vCPU, 63 MB / 3M linjer): C-locale er 2,7x hurtigere end GNU sort med 1 tråd og 1,9x med 2 tråde. I en_US.UTF-8 er parsort på niveau med GNU (strxfrm er dyrt). Komparatortilstanden (`-V`, `-R`) er ca. 20–40 % langsommere end GNU pr. tråd.

## Krav

* Linux, g++ ≥ 9 (C++17), CMake ≥ 3.13 og OpenMP (følger med gcc).
* Til test og benchmark: GNU coreutils `sort`, `python3`, `bc` og `cmp`.

## Byg

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
# binær: build/parsort
```

Med sanitizers (til fejlsøgning):

```sh
cmake -S . -B build-asan -DPARSORT_SANITIZE=ON && cmake --build build-asan -j
```

## Fejlrapport: én fil til upload

```sh
make debug-info
```

Kommandoen laver `parsort-debug-<host>-<dato>.tar.gz` i repo-roden. Filen indeholder
systeminfo, sort-version og locales, output fra `make test-quick` med timeouts samt stakspor ved
hængninger og de fejlende testcases. Upload den fil.

**Vigtigt:** testene kræver GNU coreutils `sort` som reference. Nogle distributioner (fx Ubuntu
25.10) leverer uutils/rust-`sort` som standard. Testscriptet finder selv `gnusort`/`gsort` eller
bruger `SORT=/sti/til/gnu/sort`. Uden GNU sort stopper det med en fejl.

Private locales uden root: `make test-locales` bygger en_US og da_DK med `localedef` og bruger
dem via `LOCPATH`.

## Test

```sh
# hurtig (ca. 1-2 min): målrettede tests + 2x400 tilfældige cases + parallelle stier
test/run-diff.sh build/parsort quick

# fuld (ca. 5-10 min): 10x2000 tilfældige cases i hver tilstand
test/run-diff.sh build/parsort full

# test også mod de locales, maskinen har (se `locale -a`), fx:
LOCALES=C,C.UTF-8,da_DK.UTF-8,en_US.UTF-8 test/run-diff.sh build/parsort full

# kun fuzzing, med valgfri seed og antal cases
python3 -I test/difftest.py build/parsort --cases 5000 --seed 42 --locales C,C.UTF-8
PARSORT_TINY_CHUNKS=1 python3 -I test/difftest.py build/parsort --cases 2000 --threads 1,2,3,8

# via ctest
cd build && ctest --output-on-failure

# enhedstest: nøglekodningen bevarer GNU-ordenen (kør i flere locales)
LC_ALL=C build/unit_keyenc 3000; LC_ALL=C.UTF-8 build/unit_keyenc 3000
```

Fejlende cases gemmes i `/tmp/parsort-fail/case-N.{in,args,env}`. De kan genskabes sådan:
`LC_ALL=<env> build/parsort <args> < case-N.in` sammenlignet med `sort <args> < case-N.in`.

`PARSORT_TINY_CHUNKS=1` tvinger de parallelle kodestier i gang, også for meget små input. Det er
kun til test.

## Benchmark (køres manuelt på din maskine)

```sh
# 500 MB pr. datasæt, trådantal 1,2,4,...,nproc, C og C.UTF-8, bedste af 3
bench/bench.sh build/parsort 500

# større data / bestemte trådantal
DATADIR=/stor/disk REPEAT=1 bench/bench.sh build/parsort 4000 1 2 4 8 16

# kun bestemte datasæt
KINDS="random20 urls" LOCALES=C bench/bench.sh build/parsort 1000
```

For hver kørsel skriver CSV'en (`bench-results.csv`) også:
- hvilken motor der blev brugt, og parsorts egne fasetider (`read_s`, `sort_s`, `write_s`);
- `io_only_s`: parsort uden selve sorteringen (`PARSORT_ENGINE=none`), altså kun læsning,
  linjeopdeling og skrivning;
- `cat_s`: rå læsning af filen;
- `runs_s`: den alternative strategi (`PARSORT_PSS=runs`).

Første linje i CSV'en er en kommentar med maskininfo, også hvor meget swap der er i brug.
Med de tal kan man se, hvor stor en del af tiden der ikke sorteres (Amdahl).
`make test-scaling` sammenligner fasetider for 1 og 2 tråde og fejler, hvis skaleringen
forsvinder. Den køres også som en del af `make test`.

Scriptet genererer data med `test/gen.py` og tjekker først, at output er byte-identisk med GNU
sort. Derefter skrives `bench-results.csv` med kolonnerne parsort-tid, GNU-tid, speedup i forhold
til GNU og skalering T(1)/T(P). Send gerne CSV-filen og uddata fra `nproc`/`free -g` retur.

Datasæt (`test/gen.py --kind`): `random20` (designmålet, ca. 20 tegn pr. linje), `urls` (lange
fælles prefixer), `zipf` (mange dubletter), `numeric` (bruges med `-t, -k2,2n`), `sorted`,
`reverse`, `mixed` og `fewdistinct`.

## Struktur

```
src/                      parsort-kildekode
  compare.{hpp,cpp}       port af GNU sorts sammenligningslogik (GPLv3+)
  options.{hpp,cpp}       GNU-kompatibel optionsparsing
  io.{hpp,cpp}            parallel indlæsning/linjeopdeling, parallel output-samling
  psort.hpp               stabil parallel multiway mergesort (komparatortilstand)
  gnulib/                 strnumcmp (fra gnulib) + shims
test/                     differentialtest (difftest.py, run-diff.sh), datagenerator (gen.py)
bench/bench.sh            benchmark mod GNU sort
docs/plan-parsort.md      plan og milepæle
third_party/parallel-string-sorting/   Bingmanns PSS (fork, med tlx) – motor fra M2
reference/coreutils/      GNU sort.c og strnumcmp som reference (skrivebeskyttet)
legacy/                   den tidligere parsort.cpp, man-side og testscripts
```

## Licens

GPLv3+. Der er kode fra GNU coreutils/gnulib og Bingmanns parallel-string-sorting (GPLv3).
tlx er under BSL-1.0.
