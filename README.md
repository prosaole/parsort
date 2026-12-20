# parsort

## Quick start

```sh
make            # build (CMake, Release) -> ./parsort
make test       # full differential test vs. GNU sort (C, C.UTF-8 + installed da_DK/en_US UTF-8)
make test-quick # faster subset
make upload     # make debug-info + push the tarball to branch debug-uploads
make bench-ext  # external path (-S 64M; also --compress-program zstd/gzip if installed) -> bench-results-ext.csv, -zstd.csv, -gzip.csv
make bench      # benchmark (default 50 MB; BENCH_MB=2000 starts at 16 threads, MIN_THREADS=, MEM=64M forces -S) -> bench-results.csv; data generated in parallel (GNU Parallel if installed)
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
| M3: ekstern sortering for data større end `-S` (standard-`-S` som GNU: tilgængelig RAM eller 1/8 af RAM, højst 3/4 af RAM og rlimit/2). Input læses i bidder; hver bid sorteres og deles ved splittere i bucket-stykker, der skrives sekventielt til `$TMPDIR` eller flere `-T`-mapper. Bucket for bucket læses stykkerne sekventielt, sorteres stabilt (eller merges i flere niveauer, hvis bucket'en er for stor) og skrives i rækkefølge. Der seekes ikke i tmp-filer, og `-o` kan være lig input | **færdig, grøn** |
| M4: `--compress-program` (én proces pr. åben tmp-fil, `PROG -d` ved læsning; afbrydes med SIGPIPE ved manglende program som GNU; exit 2 ved "terminated abnormally") | **færdig, grøn** |
| M5: ægte `-m` (k-vejs merge, flere niveauer med `--batch-size`, kopierer input først hvis output er et af inputtene), streaming `-c`/`-C`, `--debug` (stdout byte-identisk), `-R` byte-identisk med GNU ved `--random-source` (MD5 som GNU), oprydning af tmp-filer og kompressorprocesser ved exit og signaler, lav `ulimit -n` | **færdig, grøn** |

Ekstern sti (data > `-S`): bucket-antallet beregnes ud fra inputstørrelsen, så hver bucket normalt
kan være i RAM (ingen ekstra re-split-runde). Mens bid k+1 læses og sorteres, skriver en
baggrundstråd bid k til buckets; bid k's bucket-intervaller findes ved binærsøgning og skrives af
flere tråde samtidig (hver med sin egen kompressor, inden for fd-budgettet). I fase 2 læses
(og dekomprimeres) næste bucket, mens den aktuelle sorteres og skrives. Tmp-I/O er stadig kun
sekventiel, og filerne unlinkes med det samme.

C.UTF-8: ved opstart testes det, om `strcoll()` giver samme orden som byte-sammenligning (prober
med ASCII, alle enkeltbytes, ugyldig UTF-8, surrogater, overlange former og høje kodepunkter). I så
fald (glibc's C.UTF-8) bruges C-lokalets hurtige stier (zero-copy, memcmp-nøgler uden `strxfrm` og
strcoll-verifikation). `--debug` nævner stadig lokalets navn som GNU. `PARSORT_COLLATE_BYTES=0`
slår det fra.

Indlæsning: for almindelige filer læser arbejdertrådene selv blokkene med `pread()` parallelt; den
serielle del er kun at sætte den overskydende delvise linje foran næste blok og finde sidste
linjeskift. Linjeopdeling sker i ét SIMD-gennemløb (AVX2 med runtime-valg, ellers SSE2/memchr;
`PARSORT_SCAN=avx2|sse2|memchr`). `PARSORT_READ=serial` giver den gamle `read()`-tråd.

Bench skriver output til en rigtig fil i `DATADIR` (slettes efter hver kørsel) og måler både
`> fil`, `-o fil` og `| cat > fil` (kolonnerne `parsort_s`, `parsort_o_file_s`, `parsort_pipe_s`);
fasetræerne for alle tre ligger i `bench-results-phases.txt`.

Uden git (GitHubs tarball, eller git < 2.29, som ikke kan klone repoets SHA-256-objekter) kan der
stadig bygges og testes: versionen tages fra `VERSION`, som `git archive` udfylder med commit-hash.
`make upload` kræver en `git clone` med git ≥ 2.29; ellers uploades filen fra `make debug-info` i
hånden.

### Fasetræ (`PARSORT_VERBOSE=1` eller `2`)

Ved exit udskriver parsort et træ over alle faser fra `main()` og frem. For hver fase vises
wall-tid, CPU-tid, parallelitet (cpu/wall; ca. 1 betyder serielt) og minor page faults. Til sidst
kommer `serial_wall`, som er summen af de inderste faser med parallelitet under 1,5, og
`unaccounted` = total − summen af topfaserne. Med `=2` vises også tid pr. tråd (min, gennemsnit,
max) for de parallelle løkker, så skæv lastfordeling kan ses. Store buffere frigives ikke ved exit
(`_exit` efter sidste `write`), så der er ingen seriel oprydning.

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

* `-R` uden `--random-source` bruger tilfældige bytes, så rækkefølgen er tilfældig (ligesom GNU). Med `--random-source=FIL` er output byte-identisk.
* Fejltekster begynder med `parsort:` og ikke `sort:`. `--debug`-advarslerne på stderr følger GNU 9.4's ordlyd; stdout er byte-identisk.
* Med en kompressor, der fejler, afslutter parsort med en fejl ligesom GNU. Om exit-koden bliver 2 eller 141 (SIGPIPE), afhænger af timing, hos GNU såvel som hos parsort.
* `-c`/`-C` er streaming, men endnu ikke parallel. Den eksterne sti læser og skriver tmp-filer med én tråd ad gangen (korrekthed først).
* Hastighed er parkeret, indtil alt virker.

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

`make test` kører det hele med timeouts pr. trin:

* fuzzing mod GNU sort;
* ekstern sti med lille `-S` (300 B–4 KB), 1–3 `-T`-mapper, `--batch-size 2`, `--compress-program` (cat-wrapper, gzip, zstd);
* `-m` på forhåndssorterede filer, filer uden afsluttende newline og tomme filer;
* linjer, der er længere end `-S`, og lav `ulimit -n`;
* fejlende og manglende kompressor, SIGTERM midt i en ekstern sortering (ingen tmp-filer eller børneprocesser må blive tilbage);
* et LD_PRELOAD-tjek (`test/seekcheck.c`) af, at tmp-filer kun tilgås sekventielt (0 seeks);
* enhedstest af nøglekodningen og skaleringstesten.

`make test-quick` tager ca. 1–2 minutter.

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

`make bench-fast` (`BENCH_CONCURRENT=1`) kører målingerne for flere trådantal samtidig. Hvert
job pinnes med `taskset` til sine egne kerner, som ligger samlet efter NUMA-node, og jobbene pakkes,
så summen af tråde højst er nproc. Standardlisten er 4, 8, 16 og 32 samtidig (60 kerner på en
64-kernes maskine), og derefter P=nproc alene. Korrekthedstjekket kører i baggrunden. CSV-headeren
noterer, at kørslerne var samtidige; tiderne kan være pessimistiske, fordi jobbene deler
hukommelsesbåndbredde og page cache. `BENCH_NPROC=8` kan simulere flere kerner til test.

Bench skriver også `bench-results-phases.txt` med hele fasetræet (`PARSORT_VERBOSE=2`) for hver
kørsel. Upload den sammen med CSV'en. Kolonnerne `serial_s`, `unaccounted_s`, `cpu_s` og
`minflt` stammer fra fasetræet.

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
