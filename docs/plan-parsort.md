# Plan: parsort, en parallel GNU sort-erstatning

> **Status (2026-12-19):**
> * **Færdigt (alt grønt og byte-identisk med GNU sort i testene):**
>   * M0: korrekt reference-sti.
>   * Parallel I/O.
>   * M2: PSS/tlx-motor med normaliserede nøgler.
>   * M3: ekstern bucket-sortering med kun sekventiel tmp-I/O, `-T` og standard-`-S` som GNU.
>   * M4: `--compress-program`.
>   * M5: `-m` i flere niveauer, streaming `-c`, `--debug`, `-R` som GNU, oprydning ved
>     signaler og lave ulimits.
> * **Forenklinger, der skal optimeres senere (hastighed er parkeret efter brugerens ønske):**
>   * Den eksterne sti behandler tmp-filer med én tråd ad gangen.
>   * For store buckets merges fra deres sorterede stykker i stedet for at blive delt op igen
>     (re-split).
>   * `-c` er ikke parallel.
> * Benchmarks køres manuelt på brugerens maskine (se README.md).

*Udarbejdet 2026-12-19 på grundlag af `3f772936-til-claude.zip`. Revideret efter brugerens
instruks: Timo Bingmanns parallel-string-sorting (PSS) skal være sorteringsmotoren. Revideret
igen: **data større end RAM er hovedfokus**; `$TMPDIR`/flere `-T` og `--compress-program` er
vigtige; sekventiel tmp-I/O er hurtig, men seek er langsom.*

Målet er et UNIX-værktøj, `parsort`, der giver samme output som GNU `sort`, byte for byte, og
som skalerer med antallet af CPU'er. Der må ikke være en seriel slutfase, hvor alle data skal
igennem én tråd, som i en klassisk merge sort.

**Hovedbeslutning:** Strengsorteringen kører på **PSS** (pS5, parallel radix, LCP-merge) og
`tlx`, som begge ligger i zipfilen. Vi skriver **ikke** vores egen strengsorterer. parsort består
af det, PSS ikke har: parallel I/O, nøgleudtræk og nøglenormalisering (GNU-semantik), ekstern
sortering (partitionering til bucket-filer under run-dannelsen, kun sekventiel tmp-I/O og
kompressorprocesser) og en sekventiel outputstrøm i bucket-rækkefølge.

---

## 1. Hvad zipfilen indeholder

Zipfilen har to lag.

### 1.1 Yderste lag (`til-claude/`): to ældre prototyper

| Fil | Indhold | Vurdering |
|---|---|---|
| `main.cpp`, `sorter.{hpp,cpp}`, `io.{hpp,cpp}`, `transformed_string.{hpp,cpp}`, `common.hpp`, `Makefile` | C++17 og Boost.Interprocess. Programmet er en ekstern merge sort med chunks på 1 GiB i mmap'ede tmp-filer. Hver linje får `strxfrm()` én gang, chunks sorteres med `std::sort`, og til sidst laves en k-vejs heap-merge. | Det hele kører serielt: én tråd sorterer og én tråd merger. Der er også en fejl: filen deles ved byte-offsets uden hensyn til linjegrænser, så linjer kløves. Den ene gode idé er at køre `strxfrm` én gang pr. linje. |
| `parsort.py` | Python med `multiprocessing`. Input deles i P dele, der sorteres parallelt. Derefter merges parvist i log P runder, og hver merge paralleliseres med *merge path* (co-ranking). | Den er kun in-memory, pickling-overhead dominerer, og output skrives serielt. Co-ranking blev overvejet til den eksterne fase, men er fravalgt, fordi det kræver seek (§3.5). |
| `2026-parsort-bingman.zip` | Selve projektet (se nedenfor). | Det er hovedmaterialet. |

### 1.2 Inderste lag (`2026-parsort-bingman/`): det egentlige projekt

* **`parallel-string-sorting/`** er en fork af github.com/bingmann/parallel-string-sorting (GPLv3).
  Den er **allerede i zipfilen**, og den nuværende parsort er bygget inde i den. Indhold:
  * `src/parallel/bingmann-parallel_sample_sort.hpp`: **pS5** (parallel super scalar string
    sample sort), som er den hurtigste i artiklen "Engineering Parallel String Sorting". Varianter
    med og uden LCP-array og LCP-cache, og `parallel_sample_sort_numa` (pS5 pr. NUMA-node plus
    LCP-merge).
  * `src/parallel/bingmann-parallel_radix_sort.hpp`: parallel MSD radix på 8 bit, og på **9 bit**
    (tilføjet i forken, binærsikker, til `StringViewStringSet`).
  * `src/parallel/bingmann-parallel_mkqs.hpp`: parallel multikey quicksort.
  * `src/parallel/eberle-parallel-lcp-merge*.hpp` og `eberle-ps5-parallel-toplevel-merge.hpp`:
    **parallel multiway LCP-merge** med binary, standard eller LCP-splitting (in-memory, k sorterede
    sekvenser til ét output).
  * `src/sequential/*`: sekventielle algoritmer som msd_CE/CI-radix, mkqs, LCP-insertion,
    LCP-losertree (`bingmann-lcp_losertree.hpp`) og LCP-mergesort.
  * `src/tools/stringset.hpp`: **StringSet-konceptet**, som alle algoritmer er templates over:
    `UCharStringSet` (NUL-terminerede `unsigned char*`), `StringViewStringSet` (tilføjet i forken,
    tillader NUL i strenge) og flere. `tools/jobqueue.hpp` er PSS' egen arbejdskø på
    OpenMP-tråde og bruger libnuma.
  * `tlx/` (git-undermodul, **Boost Software License 1.0**): `tlx::sort_strings_parallel`
    (en vedligeholdt header-only pS5), `tlx::stable_parallel_mergesort` (komparatorbaseret
    parallel multiway mergesort med eksakt splitning), `multisequence_partition`/
    `multisequence_selection` (eksakt co-ranking over k sekvenser), `parallel_multiway_merge` og
    `loser_tree`.
* **`parallel-string-sorting/src/parsort.cpp`** (ca. 1550 linjer) er den nuværende `parsort`:
  * Den har en **fast path** (input passer i RAM): parallel `pread` og linjescanning til
    `std::string_view`, derefter PSS `parallel/radix9` og til sidst seriel `writev`.
  * Den har en **chunk/merge path**: en reader-tråd, N sort-workers med én tråd pr. chunk, 2
    writer-tråde og tmp-filer i `/tmp` med en sample-header. Herefter vælges splittere ud fra
    samples, og hver tråd laver en heap-merge af et nøgleinterval. Én printer-tråd skriver
    output. `-r` løses ved at skrive stigende og bagefter læse baglæns (`reverse_cat`).
  * Optioner: `-r -u -n -g -f -b -z -s -c -C -o -S --workers --sort-algo --timing`. `-k` og `-t`
    ignoreres med en advarsel. Andre ukendte optioner ignoreres helt uden besked.
  * PSS bruges **kun** i det simple C-locale-tilfælde (`use_pss()`). Alt andet (`-n`, `-f`, `-b`,
    locale) går til seriel `std::sort` med en komparator.
  * Locale bruger `strcoll` pr. sammenligning.
* **`parsort.1`** er en man-side. Den dokumenterer en fil med 929 MiB og 111M linjer:
  **1 tråd 13,7 s, 4 tråde 7,7 s (kun 1,78x)**, og GNU `sort --parallel=4` 24,7 s.
* **`test/Makefile`** og **`test-options.sh`** indeholder røgtest, test af alle algoritmer, ca. 50
  differentialtests mod `LC_ALL=C sort` og speed-targets. Sammenligningen sker via `$(...)`, så
  den er ikke byte-eksakt, og tvetydige lige-nøgler undgås bevidst. Testdata (`/tmp/big1..3`)
  lå kun på den oprindelige build-host (`vb1`). Der er ikke adgang til den; testdata genereres nu med `test/gen.py`.
* **`TODO.txt`** og git-loggen: opgave 1–5 er DONE. Åbent:
  1. *"Adapt the tool to support all options from GNU Sort (see coreutils/). Copy all you need from
     GNU Sort. Respect locale (LC_\*); run strxfrm once on each string."*
  2. *"Make a minimal patch to GNU Sort to merge --sort-algo."*

  Den historiske TODO angiver designmålet: **en server med 128 kerner, 128 GB RAM og 1 TB input
  med linjer på ca. 20 tegn (ca. 47 mia. linjer; ekstern sortering er nødvendig). Sekundært skal
  det køre på 4 kerner og 4 GB RAM.**
* **`coreutils/`** er GNU coreutils 9.11, skrivebeskyttet reference (`src/sort.c`, 5146 linjer,
  og `tests/sort/*`). Gnulib er ikke med, så `filevercmp`, `memcoll`/`xmemcoll0` og
  `hard_locale` mangler.
* **`CLAUDE.md`** og **`Makefile`** (rod) beskriver arbejdsgangen: build og test kører på
  en remote build-host via `make r-<target>`. **Den er erstattet af: brugerens egen maskine, manuel kørsel** (kommandoer i README.md). Der er tre separate git-repos (roden, PSS og coreutils).
  coreutils må aldrig committes.
* **`.claude/settings.json`** indeholder tilladelser fra et andet projekt (yt-dlp) og er
  irrelevant.

### 1.3 Krav og begrænsninger

| Emne | Krav |
|---|---|
| Sprog/build | C++17, OpenMP, CMake, bygget i PSS-forken. Licensen er GPLv3 (PSS + kode kopieret fra coreutils). tlx (BSL-1.0) er kompatibel. |
| Kompatibilitet | Alle GNU sort-optioner med byte-identisk output, også locale-sortering, og samme exitkoder (0/1/2). |
| Data | Vilkårlige bytes, også NUL i linjer. Typisk ca. 20 tegn pr. linje. Op til 1 TB. stdin og filer. |
| Tmp og ekstern sortering | **Hovedfokus.** Data > RAM. `$TMPDIR` og flere `-T`. `--compress-program` med GNU-semantik (fork/exec, pipes, `PROG -d`). Sekventiel læsning og skrivning i tmp er hurtig, men seek er langsom: tmp-filer skrives og læses kun sekventielt, og der bruges ingen `pwrite` på offsets og intet random access. |
| Hardware | Målet er 128 kerner, 128 GB og NVMe. Minimum er 4 kerner og 4 GB. Lokalt sandkassemiljø: 2 kerner, 7 GB, g++ 13, cmake 3.28, GNU sort 9.4, kun `C`/`C.utf8`, **ingen Boost-headere** (PSS inkluderer `boost/array.hpp` m.fl., som skal erstattes med `std::`, eller også skal der bygges på brugerens maskine). |

### 1.4 Fejl og flaskehalse i den nuværende `parsort.cpp`

1. **Serielle faser** forklarer de 1,78x på 4 tråde: seriel output, seriel sammenkædning af views,
   seriel `std::sort` for alle ikke-C-tilfælde, én printer-tråd, en ekstra seriel `reverse_cat`
   ved `-r`, og hver chunk sorteres med kun én tråd.
2. **`-z` er i praksis brudt.** Der splittes altid på `'\n'`, kun output bruger `\0`.
3. **Ingen sidste-instans-sammenligning** (hele linjen sammenlignes, når nøglerne er ens), så
   lige-nøgle-rækkefølgen afviger fra GNU.
4. `-n` og `-g` er implementeret ens med `strtod`. Begge afviger fra GNU (hex, eksponent,
   tusindtalsseparator, rækkefølgen konverteringsfejl < NaN < tal ved `-g`).
5. `-u`/`-s` er ikke stabile på tværs af chunks.
6. Locale-stien afkorter ved NUL (`c_str()`).
7. `/tmp` er hardkodet (`-T`/`TMPDIR` ignoreres), der er ingen signal-oprydning, exitkoden er 1 i
   stedet for 2, og `-S` har ikke GNU-semantik.
8. Splitterne er værdibaserede, så skævhed eller dubletter ødelægger lastbalancen i merge-fasen.

---

## 2. Grundprincip: hvorfor dette ikke er "bare merge sort"

En klassisk parallel merge sort, som GNU `sort --parallel` og `parsort.py`, slutter med en merge,
hvor én tråd rører alle n elementer. Speedup flader derfor ud. GNU's eksterne `mergefps` er også
seriel, og den kører i flere niveauer, når der er mange runs.

**Princippet i parsort:** Data deles **før** den dyre fase i B disjunkte *nøgleintervaller*
(buckets). In-memory sker det inde i pS5. Eksternt sker det allerede under run-dannelsen: hvert run
skrives som separate, sekventielt skrevne bucket-filer (§3.5). Bucket i fra alle runs merges
uafhængigt af én tråd. Output er bucket 0, 1, 2, … skrevet sekventielt i rækkefølge.

**Ingen seek og ingen `pwrite` på offsets** i tmp-filer eller i output. Vi antager, at sekventiel
I/O i `$TMPDIR` er hurtig, mens seek er langsom. Desuden kan komprimerede tmp-filer
(`--compress-program`) kun læses sekventielt fra starten.

Det, der stadig er serielt:
- splittervalg (lille), og
- den sekventielle skrivning af det endelige output.

Det sidste er rå skrivebåndbredde med memcpy-lignende omkostning, ikke sammenligningsarbejde. Alt
CPU-arbejde (split, nøgler, sortering, merge, komprimering) er parallelt.

---

## 3. Sorteringsmotor: parallel-string-sorting

### 3.1 Hvorfor PSS og ikke en egen sorterer

* pS5 og den parallelle radix er state of the art for parallel strengsortering i delt hukommelse.
  De er velbenchmarkede (Bingmann/Sanders/Eberle) og er allerede integreret og målt i forken.
* De er allerede ægte parallelle: sample sort med splittertræ, lighedsbuckets, rekursiv
  parallel nedbrydning og en arbejdskø. Der er ingen seriel slut-merge.
* Det, der gør parsort langsom i dag, er **ikke** PSS men alt omkring det (§1.4). Den målte
  1,78x skyldes serielle I/O- og komparatorstier.
* **Konklusion:** Vi bygger ikke en egen strengsorterer. Vi bygger egen kode kun dér, hvor PSS
  ikke dækker behovet (§3.8).

### 3.2 Hvilke PSS- og tlx-algoritmer der bruges til hvad

| Opgave | Algoritme | Begrundelse |
|---|---|---|
| In-memory sortering af nøgler, generelt (lange nøgler, fælles prefixer, locale-nøgler) | **pS5**: `bingmann_parallel_sample_sort::parallel_sample_sort_base` / `..._lcp_base`, eller `tlx::sort_strings_parallel` | Den hurtigste generelle. LCP-varianten giver LCP-arrayet gratis, og det bruges i merge'en. |
| Korte og tilfældige nøgler (designmålet: 20 tegn), og binære data med NUL | **parallel radix 9 bit** (`parallel_radix_sort_9bit_generic`, `StringViewStringSet`) | Den nuværende standard. Binærsikker uden kodning. |
| Mange dubletter, få forskellige nøgler | pS5 (lighedsbuckets) eller parallel mkqs | Lighedsbuckets afslutter grupper af lige nøgler billigt. |
| NUMA-maskiner (128 kerner, flere sokler) | `parallel_sample_sort_numa` / **Eberle pS5 + parallel top-level LCP-merge** | pS5 pr. NUMA-node på lokal hukommelse, derefter parallel LCP-merge med LCP-splitting. Mergen er parallel, så der er ingen seriel rod. |
| Sekventiel sortering af én bucket i egne workers | `bingmann::msd_CE0`, `mkqs`, `lcp_insertion_sort` | Bruges, hvor parsort selv har partitioneret (fx run-blokke fra stdin-pipelinen). |
| Sortering af hvert run i den eksterne fase 1 | Samme som in-memory (pS5/radix9 på alle P kerner) | Hvert run er et in-memory-problem. |
| k-vejs merge af én buckets R sorterede stykker i fase 2 | **LCP-loser-tree** (`sequential/bingmann-lcp_losertree.hpp`) eller `tlx::loser_tree` | Sekventielt pr. bucket. Mange buckets merges samtidig på hver deres tråd. |
| Komparatortilstand (fx `-V`, eller reference/orakel) | `tlx::stable_parallel_mergesort` med GNU-`compare()` som komparator | Den er komparatorbaseret, stabil og parallel med eksakt multiway-splitning, og har ingen seriel rod. |

Valget foretages ved kørsel ud fra en hurtig stikprøve (gennemsnitlig nøglelængde og
LCP-/dublet-estimat), eller med `--sort-algo` (beholdes og udvides med `ps5`, `ps5-lcp`,
`radix9`, `mkqs`, `numa`, `tlx`). Endelig standard fastlægges i M7 ved benchmark.

### 3.3 Integration: API, StringSet og hukommelseslayout

**Hvad PSS forventer:** et array af strenge (pointere) via et StringSet, og den sorterer
*pointer-arrayet* på stedet efter strengindhold (byte-orden, `unsigned char`). Det er **ikke
stabilt**, og der er ingen komparator. pS5, radix8 og mkqs læser 8-byte-nøgler med
`get_key`/`get_uint8`, hvor strengslut kodes som byte 0. **En 0x00-byte inde i en streng kan
derfor ikke skelnes fra strengslut** i de algoritmer. Kun radix9 med `StringViewStringSet` er
binærsikker.

**parsorts design oven på det:**

1. **Nøglepost (key record)** pr. input-record i en arena, som hver tråd fylder for sig:
   ```
   [u64 record_offset][u32 record_len][u32 key_len][ key bytes ... ][0x00]
                                                    ^ pointer, som PSS sorterer
   ```
   PSS får pointere til `key bytes`. Efter sorteringen findes den oprindelige record i O(1) ved
   `ptr - 16`. Til `-u` er `key_len` kendt uden `strlen`.
2. **Nøglerne gøres NUL-fri** (§4.2: escape `0x00 → 0x01 0x02` og `0x01 → 0x01 0x03`, med én
   afsluttende 0x00). Så er alle nøgler gyldige C-strenge, og **alle** PSS-algoritmer (pS5,
   LCP-varianter, Eberle-merge, tlx) kan bruges med `UCharStringSet`, som er deres hurtigste og
   mest testede sti.
3. **Zero-copy-hurtigsti** (C-locale, ingen `-k`/modifikatorer, hvilket er det almindelige
   tilfælde): record-split tjekker parallelt, om input indeholder 0x00. Hvis ikke, overskrives
   separatoren (`'\n'`) med `'\0'` direkte i input-bufferen. Linjerne *er* så nøglerne, og pS5
   eller radix sorterer `char*` direkte uden kopiering. Indeholder input NUL, bruges radix9 med
   `StringViewStringSet` (som nu) eller den escapede nøglearena.
4. **Stabilitet (`-s`, `-u`) oven på en ustabil sorterer:** input-indekset (u64) tilføjes som
   NUL-fri big-endian-suffiks (7 bit pr. byte med høj bit sat). Så er alle nøgler unikke, og en
   ustabil sortering giver stabil rækkefølge. Uden `-s`/`-u` bruges sidste-instans (hele linjen)
   som suffiks. Er det stadig ens, er linjerne byte-identiske, og rækkefølgen er ligegyldig for
   output.
5. **Tråde:** PSS' `JobQueue` kører på `omp_get_max_threads()`. parsort sætter
   `omp_set_num_threads(P)` ud fra `--parallel`. PSS kaldes ikke fra flere af parsorts tråde
   samtidig (indlejret parallelitet). Hvor parsort selv parallelliserer over buckets, bruges de
   sekventielle PSS-algoritmer.
6. **libnuma** gøres valgfri (`#ifdef`, eller en stub til `numa_run_on_node`) til 4-kernes-
   maskiner uden libnuma.

**Byggesystem:** Det fortsætter i `parallel-string-sorting/` (CMake). parsort-targetet linker
kun de nødvendige PSS-filer (i dag linkes hele `PSSLIB_SOURCES`, inklusive Rantala og burstsort)
og `tlx`. Boost-afhængigheder i de headere, vi bruger (`boost/array`, `static_assert`,
`integral_constant`), erstattes med `std::`, så der kan bygges uden Boost. Upstream-forskelle
holdes i separate commits i PSS-repoet, som `CLAUDE.md` foreskriver.

**Licens:** PSS er GPLv3, kode fra coreutils `sort.c` og gnulib er GPLv3+, og tlx er BSL-1.0.
parsort distribueres som **GPLv3**. Copyright-headere bevares i kopieret kode.

### 3.4 In-memory-forløb (data ≤ budget)

```
input ─► parallel læsning (pread/mmap) ─► parallel record-split (\n eller \0)
      ─► parallel nøgleudtræk og -normalisering til nøglearena (eller zero-copy)
      ─► PSS: pS5 / radix9 / NUMA-pS5+LCP-merge (alle P kerner)
      ─► (-u: parallel dedup pr. interval, grænsepar tjekkes)
      ─► parallel samling af outputblokke ─► én writer skriver sekventielt (dobbeltbuffering)
```

* **Parallel læsning:** P tråde læser hver deres byte-interval med `pread` (NUMA first-touch).
* **Record-split:** tælle-passage, prefix-sum og skrive-passage placerer deskriptorer direkte i
  ét array uden seriel sammenkædning (i dag sker det serielt).
* **`-r` uden `-s`/`-u`:** PSS sorterer stigende, og output gennemløbes baglæns. Med `-s`/`-u`
  bruges komplementeret indekssuffiks (stigende indeks inden for lige nøgler efter vending),
  eller nøglebytes kodes komplementeret (§4.2). `reverse_cat` fjernes.

### 3.5 Ekstern sortering (data > budget): **hovedfokus**

Forudsætninger fra brugeren:
- data er større end RAM;
- `$TMPDIR` og flere `-T` skal understøttes;
- `--compress-program` skal virke som i GNU;
- sekventiel læsning og skrivning i tmp er hurtig, seek er langsom.

Designet bruger derfor **kun sekventielle strømme** i tmp: hver tmp-fil skrives én gang fra start
til slut og læses én gang fra start til slut, eventuelt gennem en kompressor eller dekompressor.

**Valg: partitionering under run-dannelsen (ekstern sample sort).** Fase 1 skriver hvert run som B
bucket-filer, én pr. nøgleinterval. I fase 2 læser en tråd bucket i fra alle runs sekventielt og
merger uafhængigt af de andre tråde. Der er ingen co-ranking og ingen seriel slut-merge. Den
tidligere plan (co-ranking via sparsomt indeks) er droppet, fordi den kræver seek i run-filer, og
fordi komprimerede runs slet ikke kan seekes.

```
fase 0  splittere:  første RAM-fyldning (stdin) eller sampling-pass (regulær fil)
                    → B-1 splittere (+ lighedsbuckets for hyppige nøgler)
fase 1  runs:       læs ≈ budget/2 → record-split → nøgler → PSS-sortering (alle P kerner)
                    → skær det sorterede array ved splitterne (binær søgning, gratis)
                    → bucket-filer run_r/bucket_b, skrevet sekventielt og parallelt
                      af I/O-tråde, hver gennem sin egen kompressorproces
                    (ping-pong: run r skrives, mens run r+1 læses og sorteres)
fase 2  buckets:    tråd tager bucket b (i stigende rækkefølge fra en kø)
                    → læser run_0/b, run_1/b, … sekventielt (én dekompressor ad gangen)
                    → merger de R sorterede stykker i RAM (LCP-loser-tree)
                    → afleverer outputblok b til writer
output:             én writer-tråd skriver blok 0, 1, 2, … sekventielt (dobbeltbuffering)
```

#### Fase 0: splittervalg

* **Regulær inputfil** (`fstat` S_ISREG): en *sampling-pass* læser S jævnt fordelte blokke
  (fx 256 blokke à 1 MiB) og udtrækker nøgler fra hele linjer. Den seeker i *inputfilen*, ikke i
  tmp. Antallet af seeks er få hundrede, og det kan slås fra (`--no-sample-pass`), hvorefter
  splitterne tages fra første fyldning.
* **stdin/pipe:** splitterne tages fra den første RAM-fyldning. Den skal alligevel sorteres som
  run 0, og den sorterede rækkefølge giver kvantiler direkte.
* **Oversampling og antal buckets:**
  `B = max(4·P, ⌈2·P·N_est / M⌉)`, så hver bucket i fase 2 kan ligge i RAM med P buckets aktive
  samtidig (M = budget). Ved stdin er `N_est` ukendt, og B sættes ud fra en antagelse
  (konfigurerbar), mens rekursiv re-split fanger fejlskøn (se nedenfor).
* **Lighedsbuckets:** En nøgle, der optræder i ≥ 1/B af samplet, får sin egen bucket med værdien
  "= s", ligesom pS5's equal buckets. Sådan en bucket skal ikke sorteres i fase 2.

#### Fase 1: run-dannelse med bucket-filer

1. Et input-stykke på ca. budget/2 læses. Ping-pong betyder, at den anden halvdel er under
   skrivning fra det forrige run.
2. Stykket sorteres af PSS med alle P kerner (§3.3–3.4), med indekssuffiks hvor `-s`/`-u`
   kræver det.
3. Det sorterede array skæres ved splitterne med B binære søgninger, hvilket er gratis.
4. **Bucket-filerne skrives sekventielt og parallelt af dedikerede I/O-tråde.** Hver tråd tager
   en bucket ad gangen og strømmer dens records (de originale linjer, ikke nøglerne) til
   `run_r.bucket_b` i en `-T`-mappe valgt round-robin over (r + b) mod D. Ved
   `--compress-program` går strømmen gennem en pipe til en kompressorproces (§3.6). Linjerne er
   allerede sorteret, så hver fil skrives fra start til slut én gang.
5. Pr. (run, bucket) gemmes metadata i RAM: antal records, ukomprimerede bytes og min/maks-nøgle.
   Det bruges til lastbalance, til at opdage for store buckets og til at genkende buckets, hvor
   alle nøgler er ens.
6. **Allerede sorteret input** (almindeligt ved `cat sorted | sort`): hvis hvert runs min ≥ det
   forriges maks, er der ingen overlap. Så bruges en "run-konkatenering": hver bucket indeholder
   data fra få runs, og fase 2 bliver ren kopiering. Ekstremtilfældet håndteres af re-split.

Antallet af filer er R·B. For 1 TB, M = 128 GB og P = 128 er R ≈ 16 og B ≈ 2048, altså ca.
32.000 filer à ca. 30 MB. Det er acceptabelt for et filsystem. Om nødvendigt bruges
undermapper pr. run. Hvis R·B bliver for stort, øges grupperingen, så flere tilstødende buckets
deler én fil (en "bucket-gruppe"). Gruppen er så enheden i fase 2, og den læses stadig
sekventielt fra start.

#### Fase 2: uafhængig merge pr. bucket

* **Standardtilstand (bucket passer i RAM):** Tråden læser bucket b's R stykker **efter hinanden**
  (run 0, run 1, …), med én dekompressor ad gangen pr. tråd, ind i en RAM-buffer. Derefter laves
  record-split og nøgle-genudtræk. Tmp-filerne gemmer kun linjer, så nøglerne beregnes igen; det
  er parallelt og billigt. Så merges de R sorterede sekvenser i RAM med PSS' **LCP-loser-tree**
  (`sequential/bingmann-lcp_losertree.hpp`). Ved lighed vinder det laveste run-nummer. Det
  bevarer input-rækkefølgen, fordi runs er fortløbende input-segmenter, så `-s`/`-u` er korrekte.
  Alternativt bruges en sekventiel PSS-sortering af bucketen (msd_CE), hvis den måles hurtigere.
  * Åbne filer/processer pr. tråd: 1. I alt i fase 2: P dekompressorer.
* **Lighedsbucket eller bucket med min = maks:** ingen sortering. Stykkerne kopieres i
  run-rækkefølge, og ved `-u` udskrives kun den første linje. Dermed bliver massive dubletter
  O(n) kopiering og ikke et lastbalanceproblem.
* **For stor bucket** (ukomprimeret størrelse > M/P, som skyldes skæv fordeling eller fejlskøn ved
  stdin): **rekursiv re-split.** Bucketens stykker læses sekventielt, nye splittere vælges ud fra
  et reservoir-sample, der er opsamlet for bucketen i fase 1 (eller ud fra første del af
  stykkerne), og records partitioneres i sub-bucket-filer, igen sekventielt og eventuelt
  komprimeret. Hvert stykke er sorteret, så sub-bucket-filerne fra stykke r er også sorterede
  runs. Derefter behandles sub-buckets rekursivt i rækkefølge. Det koster én ekstra passage, men
  kun over de skæve data. Flere tråde kan re-splitte forskellige store buckets samtidig.
* **Streaming-merge (reserve):** når en bucket hverken passer i RAM eller kan re-splittes (fx få
  forskellige nøgler med enorme lighedsgrupper, der ikke er markeret som lighedsbucket), merges de
  R stykker strømmende med R samtidige dekompressorer. Det er begrænset af `--batch-size`
  (NMERGE, standard 16 som i GNU). Er R større, merges der i flere niveauer: grupper af ≤ NMERGE
  stykker merges til mellemfiler, som igen merges, alt sekventielt.
* **Rækkefølge og lastbalance:** buckets uddeles fra en kø i stigende b, så outputtet kan
  strømme. Mindst P og typisk 2P buckets er i gang ad gangen, og en hukommelsesgrænse bestemmer,
  hvor mange færdige blokke der må vente på writeren.

#### Output: sekventielt i bucket-rækkefølge

* Én writer-tråd skriver færdige bucket-blokke i rækkefølge 0, 1, 2, … til output (fil, pipe eller
  tty) med store `write()`-kald og dobbeltbuffering. Fase 2-tråde fylder blokke foran writeren.
* **Backpressure og spill:** hvis næste bucket i rækken ikke er færdig, venter writeren. Hvis
  hukommelsen til ventende blokke er opbrugt, (a) stopper trådene med at tage nye buckets, eller
  (b) en bucket langt fremme spilles til sin egen tmp-fil (sekventiel og evt. komprimeret) og
  konkateneres, når det er dens tur. Den bucket, der står forrest i køen, strømmer altid direkte
  til output, også i streaming- eller re-split-tilstand.
* `-o FIL` åbnes og valideres i starten, som GNU gør, men trunkeres/skrives først i fase 2. Da er
  hele input læst, så `sort -o f f` er sikker uden ekstra kopi.
* `-u`: dedup pr. bucket. Lige nøgler ligger altid i samme bucket, fordi buckets er
  værdiintervaller og lighedsbuckets er hele, så der er ingen grænsetilfælde mellem buckets.
* `-r`: buckets skrives i faldende rækkefølge (B-1 … 0), og hver bucket merges faldende. Med
  `-s`/`-u` bruges kodet `-r` (§4.2), så lige nøgler bevarer input-rækkefølgen.

#### I/O-volumen

Input læses 1×, tmp skrives 1×, tmp læses 1× og output skrives 1×. Re-split tilføjer 1 læsning og
1 skrivning, men kun for skæve buckets. Sampling-passen læser få MB. Det svarer til GNU sorts
bedste tilfælde, men uden GNU's ekstra merge-niveauer ved mange runs og uden seriel merge.

#### Alternativer, der er overvejet og fravalgt

* **Runs + co-ranking via sparsomt indeks** (forrige planversion): kræver seek i run-filer og
  virker ikke med komprimerede runs.
* **Runs + klassisk seriel k-vejs merge** (GNU): en seriel flaskehals.
* **Runs + parallel streaming-merge pr. værdiinterval** med splittere bestemt efter fase 1: hver
  tråd skal læse alle runs fra start og springe data uden for intervallet over. Det giver P·R
  læsninger af alt data, eller seek. Partitionering under run-dannelsen undgår det.

### 3.6 Komprimering af tmp-filer (`--compress-program`)

Semantikken er som GNU's:
- **komprimering:** `PROG` læser stdin og skriver stdout;
- **dekomprimering:** `PROG -d`.

parsort starter processer med `posix_spawn`/`fork+exec`:
- **skrivning:** stdin er en pipe fra parsort, og stdout er tmp-filen (åbnet `O_WRONLY|O_CREAT|O_EXCL`);
- **læsning:** stdin er tmp-filen, og stdout er en pipe til parsort.

* **Én kompressorproces pr. åben tmp-fil.** Kompressorerne kører parallelt som separate processer
  og bruger derfor andre kerner end sorteringen. Det skal medregnes i trådbudgettet: et
  `--compress-procs`-loft med standard P.
* **Grænser:** maksimalt antal samtidige processer og fd'er:
  `C_max = min(--compress-procs, (RLIMIT_NOFILE - reserve)/2, RLIMIT_NPROC-reserve)`.
  * I fase 1 skriver højst C_max I/O-tråde bucket-filer samtidig. Hver tråd skriver en hel bucket
    færdig, før den tager den næste, så det højst er én fil og én proces pr. I/O-tråd.
  * I fase 2 bruger standardtilstanden én dekompressor pr. tråd.
  * Streaming-merge har en fan-in på højst NMERGE (`--batch-size`, standard 16) og ellers flere
    niveauer.
* **Ikke-blokerende sortering:** sorterede data ligger i RAM-halvdelen fra run r. Dedikerede
  I/O-tråde dræner til pipes, mens sort-trådene arbejder på run r+1 i den anden halvdel. Pipe-
  bufferen øges med `F_SETPIPE_SZ` (fx 1 MiB), og der skrives store blokke. Hvis kompressorerne er
  for langsomme, stopper læsningen af nyt input (bounded memory) i stedet for at sort-trådene
  blokerer midt i arbejdet. `--timing` rapporterer tid ventet på kompressor, så flaskehalsen er
  synlig.
* **Fejl:**
  - kan `PROG` ikke startes (`ENOENT`, `EAGAIN`), skrives filen ukomprimeret, som GNU gør, og det
    markeres i metadata;
  - en kompressor eller dekompressor med exitstatus ≠ 0 giver fejl og exit 2;
  - børn reapes, og ved SIGINT/SIGTERM afsluttes børnene, og tmp-filerne slettes.
* **Pipeline-overlap i fase 2:** mens tråden merger bucket b, kan den næste buckets første stykke
  allerede dekomprimeres (prefetch, 1 ekstra proces pr. tråd, inden for C_max).
* **Valg af kompressor** (benchmarkes): `cat` (ingen komprimering, men samme kodesti),
  `lz4`/`zstd -1` (hurtige), `gzip -1`. Typiske tekstlinjer komprimerer 3–5×, og det kan gøre
  tmp-I/O billigere end CPU-tiden.

### 3.7 Input fra pipe, in-memory-output og `-c`

* **stdin/pipe:** Én tråd laver kun store `read()` (4–16 MiB) til en kø. Split, nøgleudtræk og
  sortering foregår parallelt. Er stdin en regulær fil, bruges parallel `pread` på *input*, som
  ikke er tmp.
* **In-memory-output** (data ≤ budget, ingen tmp): trådene samler sammenhængende outputblokke
  parallelt fra det sorterede pointer-array (memcpy pr. record). Én writer skriver dem
  sekventielt i rækkefølge med dobbeltbuffering. Der bruges ikke `pwrite` på offsets.
* **`-c`/`-C`:** input deles i P intervaller. Nabopar og grænsepar tjekkes parallelt, og den
  første uorden rapporteres (mindste globale linjenummer).

### 3.8 Hvornår en egen løsning er nødvendig

PSS er en ren in-memory-strengsorterer uden komparator, uden stabilitet og uden I/O. parsort skal
selv levere:

1. **Parallel I/O og record-split** (\n / \0), sekventiel outputstrøm og `-o` = input.
2. **Nøgleudtræk og normalisering** (§4): GNU-semantik som byte-strenge.
3. **Stabilitet og `-u`** via indekssuffiks og tie-break på run-nummer.
4. **Ekstern sortering:** splittervalg, bucket-filer, kompressorprocesser, fase 2-planlægning,
   re-split og spill. PSS bidrager med sorteringen af hvert run og med LCP-loser-tree'et til
   merge'en.
5. **Komparatortilstand** for det, der ikke kan kodes billigt (`-V`, locale-hybrid). Motoren er
   `tlx::stable_parallel_mergesort` med den porterede GNU-komparator.
6. **Egen sorterer** kun, hvis benchmarks (M7) viser, at den slår PSS tydeligt. Kandidater: LSD-
   radix på faste korte nøgler (`-n`), eller in-place-partitionering ved lille RAM.

---

## 4. GNU sort-semantik oven på en ren strengsorterer

### 4.1 Strategi: korrekthed først, hastighed bagefter

1. **Komparatortilstand (reference):** GNU's `keycompare()`/`compare()` porteres fra
   `coreutils/src/sort.c`: `begfield`/`limfield`, `numcompare` (`coreutils/gl/lib/strnumcmp-in.h`),
   `general_numcompare`, `getmonth`, `human_numcompare`, `filevercmp` (fra gnulib), `xmemcoll0`,
   fold-/ignore-tabeller og random-hash (`-R`). Motoren er `tlx::stable_parallel_mergesort`. Den
   er parallel og byte-korrekt for **alle** optioner, og den er orakel for den hurtige sti.
2. **Normaliseret nøgle (PSS-stien):** hver records nøgle oversættes *én gang* (parallelt) til
   en NUL-fri byte-streng, hvis `memcmp`-orden er lig GNU-ordenen. Derefter sorterer PSS.
   Tilstanden valideres differentielt mod komparatortilstand.

### 4.2 Nøgle-kodning (byte-sammenlignelig og NUL-fri)

En nøgle er en sammenkædning af segmenter, ét pr. `-k` (eller hele linjen), plus et suffiks
(sidste-instans eller indeks).

* **Escaping (stigende segment):** `0x00 → 0x01 0x02`, `0x01 → 0x01 0x03`, alle andre bytes
  uændrede. Segmentterminatoren er `0x01 0x01`. Terminatoren sorterer før enhver fortsættelse, så
  et kortere segment sorterer før et længere med samme prefix. Escapes bevarer 0x00 < 0x01 < 0x02.
  Hele nøglen afsluttes med én 0x00, og den er den eneste 0x00 i nøglen. Segmenterne er
  præfiksfri, så sammenkædningen er entydig.
* **`-r` pr. nøgle (faldende segment):** hver byte komplementeres (b → 0xFF−b) og escapes
  derefter: `0x00 → 0x01 0x02`, `0x01 → 0x01 0x03`, `0xFF → 0xFF 0xFE`. Terminatoren er
  `0xFF 0xFF`, så det kortere segment sorterer *efter* det længere, som omvendt orden kræver.
  Begge skemaer verificeres med enhedstesten i §7.4.
* **`-k POS1[,POS2]`, `-t SEP`:** feltgrænser findes med porteret `begfield`/`limfield`
  (`-b`-flag pr. position, tomme felter ved `-t`, `-t '\0'`). Feltets bytes udgør segmentet.
* **`-f`/`-d`/`-i`/`-b`:** GNU's tabeller (`fold_toupper`, `nondictionary`, `nonprinting`,
  blanke) anvendes under udtrækket.
* **Locale (`LC_COLLATE` ≠ C):** `strxfrm()` én gang pr. record/felt, som TODO foreslår.
  NUL-segmenter transformeres hver for sig, ligesom `xmemcoll0` gør. glibc-`strxfrm` giver ofte
  3–5× linjelængden. Når budgettet er stramt, bruges **hybridtilstand**: et fast prefix af
  `strxfrm` (16–32 bytes) som PSS-nøgle, og grupper af lige prefixer efter-sorteres med `strcoll`
  i parallel komparatortilstand. GNU falder tilbage på `memcmp`, når `strcoll` siger ens; det
  følges præcist som i `compare()`.
* **`-n`:** dekoderen fra `strnumcmp-in.h` (blanke, `-`, cifre, locale-tusindtalsseparator og
  decimaltegn). Ordenbevarende kodning: fortegn, antal heltalscifre, cifre uden foranstillede
  nuller og uden efterstillede decimal-nuller. Negative tal komplementeres. Ikke-tal er 0.
* **`-g`:** `strtold` giver klassebyte (konverteringsfejl < NaN < tal) plus IEEE-bits med vendt
  fortegn. NaN ordnes efter bitmønster, som `nan_compare` gør.
* **`-h`:** (fortegn, SI-suffiks, tal). **`-M`:** månedsindeks 0–12. **`-R`:** hash(salt, nøgle).
* **`-V`:** komparatortilstand (§3.8).
* **Sidste-instans:** når hverken `-s` eller `-u` er givet, tilføjes hele linjen (bytes, eller
  `strxfrm` i locale) som suffiks, præcis som i `compare()`.
* **`-s`/`-u`:** suffikset er input-indekset (§3.3 pkt. 4). Ved `-u` udskrives den første record i
  hver gruppe af lige nøgler, sammenlignet uden suffiks.

**Hurtigsti-hierarki:** (1) zero-copy-linjer → (2) NUL-fri nøglearena → (3) radix9 på binære
views → (4) komparatortilstand. Det vælges automatisk ud fra optioner og data.

### 4.3 Optioner

| Option | Plan |
|---|---|
| `-b -d -f -g -h -i -M -n -R -V -r` (globale og som `-k`-modifikatorer) | §4.2. GNU's regel følges: globale modifikatorer gælder for nøgler uden egne. |
| `-k`, `-t` | `struct keyfield` og parser porteres fra sort.c. Forældet `+POS1 -POS2` får lav prioritet. |
| `-s`, `-u` | Indekssuffiks og dedup (§4.2). |
| `-o FIL` | Valideres før sortering, som GNU gør, og skrives sekventielt i bucket-rækkefølge, når alt input er læst. Derfor er `-o` = input sikkert (§3.5). |
| `-z` | `\0` som separator i **alle** stier. |
| `-S SIZE` | GNU-semantik (`%`, `b K M G T…`, standardenhed K). Budgettet medregner nøglearena og PSS' shadow-array (pS5 allokerer et ekstra pointer-array). |
| `--parallel=N` | Antal tråde (standard: alle CPU'er; GNU's standard er maks. 8). `OMP_NUM_THREADS` respekteres, og `--workers` beholdes som alias. |
| `-T DIR` (flere), `TMPDIR` | Bucket-filer fordeles round-robin over (run + bucket) mod D, så alle enheder skrives og læses samtidigt og sekventielt. Oprydning ved exit og ved SIGINT/TERM/HUP/PIPE, inklusive kompressorbørn. |
| `--compress-program=PROG` | §3.6: én proces pr. åben tmp-fil, `PROG -d` ved læsning, grænsen `C_max`, fallback som GNU. Ny parsort-option: `--compress-procs=N`. |
| `--batch-size=N` | NMERGE: maksimal fan-in ved streaming-merge (standard 16 som GNU), og ellers flere niveauer. |
| `-m` | Inputfilerne læses sekventielt én gang og splittes i bucket-filer (de er allerede sorteret, så det er fase 1 uden sortering). Derefter følger fase 2. |
| `--files0-from`, `--random-source`, `--debug`, `--sort=WORD`, `--help`, `--version` | Implementeres. `--debug` har lav prioritet. |
| `-c`, `-C`, `--check[=…]` | §3.7. Diagnoseformat som GNU. |
| `--sort-algo`, `--timing` | parsort-specifikke. `--sort-algo` vælger PSS-algoritmen (§3.2). |
| Ukendt option | Fejl med exit 2. Aldrig stille ignorering. |

---

## 5. Milepæle

Ekstern sortering er hovedfokus, så den rykkes frem: M3 er den eksterne kerne, og den bygges
oven på M1–M2. Komparatortilstand og den simple nøglesti kommer først, så ekstern sortering kan
testes for korrekthed fra starten.

| # | Milepæl | Indhold | Færdig når |
|---|---|---|---|
| **M0** | Infrastruktur og baseline | PSS-headerne, vi bruger, fjernes fra Boost, og libnuma gøres valgfri (lokalt build), eller der bygges på brugerens maskine (manuel kørsel). Byte-eksakt differential-harness. Datagenerator. **Seek-detektor** (§7.6). Den nuværende parsort og GNU sort måles (`-S` lille, `--compress-program`) pr. fase. Mikrobenchmark af PSS-algoritmerne. | Baseline-tabel og en harness, der fejler på de kendte fejl. |
| **M1** | GNU-optioner + komparatortilstand | `getopt_long` med GNU-tabellen, keyfield-parser, port af `compare()` og gnulib-dele, med `tlx::stable_parallel_mergesort` som motor (in-memory). | Byte-identisk med GNU for alle optionskombinationer i C og C.utf8. |
| **M2** | Parallel in-memory-sti med PSS | Parallel læsning/record-split, `-z` overalt, zero-copy og nøglearena (§3.3), NUL-fri kodning (§4.2), indekssuffiks, sekventiel outputstrøm med parallel blok-samling. | Differentiel fuzzing PSS ↔ komparator ↔ GNU er grøn. ≥ 3,5x på 4 kerner (C-locale). |
| **M3** | **Ekstern kerne uden komprimering** | Splittervalg (sampling-pass/første fyldning, lighedsbuckets), run-dannelse med PSS på alle kerner, bucket-filer skrevet sekventielt af I/O-tråde, `-T` round-robin, `TMPDIR`, metadata, fase 2 i standardtilstand (sekventiel læsning af stykker, LCP-loser-tree med run-tie-break), sekventiel writer med dobbeltbuffering og spill, `-o` = input, signaloprydning. | Byte-identisk med GNU for input ≫ `-S` (fx `-S 1M`–`64M`): stdin, regulær fil, sorteret, omvendt, alle-ens, Zipf. **Nul ikke-sekventielle tmp-tilgange** målt med seek-detektoren. |
| **M4** | **`--compress-program`** | Kompressor-/dekompressorprocesser (spawn, pipes, `-d`), `C_max`-grænser, F_SETPIPE_SZ, ikke-blokerende I/O-tråde, fallback ved spawn-fejl, fejl ved exit ≠ 0, oprydning af børn, prefetch-dekomprimering. | Grøn med `cat`, `gzip`, `zstd`, `lz4`, en langsom kompressor og en fejlende kompressor (§7.5). Ingen fd- eller proceslæk. |
| **M5** | **Robusthed ved skævhed og store data** | Rekursiv re-split med reservoir-samples, run-konkatenering ved sorteret input, streaming-merge med NMERGE/`--batch-size` og flere niveauer, bucket-grupper ved mange filer, `-m` (bucket-split af sorterede inputs), adaptiv B ved stdin. | Grøn på skæve og fjendtlige fordelinger (§7.4). Hukommelse inden for `-S`. fd/proc inden for grænserne. |
| **M6** | Locale og resten af optionerne | `strxfrm`-nøgler, locale-hybrid, `-V`, `-R`, parallel `-c`/`-C`, `--files0-from`, `--debug`, forældet syntaks. | GNU's sort-testsuite er portet og grøn. Locale-tests på brugerens maskine (manuel kørsel). |
| **M7** | Benchmark og tuning | Algoritmevalg, B/oversampling, run-størrelse, antal I/O-tråde vs. sort-tråde vs. kompressorer, NUMA, bufferstørrelser. Kørsel ved 1 TB på maskinen med 128 kerner. | Benchmark-rapport (§8). |
| **M8** | Dokumentation og GNU-patch | Opdateret `parsort.1` (ekstern algoritme, `-T`, `--compress-program`). TODO-opgave 2: et lille patch til GNU sort `--sort-algo`. | Reviewet. |

---

## 6. Filstruktur

```
parallel-string-sorting/src/parsort/
  main.cpp            getopt_long (GNU long_options), dispatch, exitkoder
  options.{hpp,cpp}   SortOpts, struct keyfield, -k/-t/-S/--parallel/--batch-size
  compare.{hpp,cpp}   port af GNU keycompare/compare + hjælpefunktioner (komparatortilstand)
  keyenc.{hpp,cpp}    NUL-fri byte-sammenlignelig nøglekodning, strxfrm, prefix-nøgler
  keyarena.{hpp,cpp}  nøglepost-layout, tråd-lokale arenaer
  engine.{hpp,cpp}    PSS/tlx-adapter: algoritmevalg, omp-trådantal
  records.{hpp,cpp}   parallel record-split (\n / \0), NUL-detektion, zero-copy
  input.{hpp,cpp}     parallel pread af input, stdin-blokpipeline
  splitters.{hpp,cpp} sampling-pass, splittere fra første fyldning, lighedsbuckets,
                      reservoir-samples pr. bucket
  runs.{hpp,cpp}      run-dannelse: sortér, skær ved splittere, bucket-metadata
  tmpstore.{hpp,cpp}  tmp-filer: -T/TMPDIR round-robin, sekventielle writer/reader-strømme,
                      signaloprydning, fd-regnskab
  compress.{hpp,cpp}  --compress-program: spawn, pipes, -d, C_max, reaping, fallback
  iothreads.{hpp,cpp} I/O-trådpulje til bucket-skrivning og prefetch med backpressure
  bucketmerge.{hpp,cpp} fase 2: standard (i RAM, LCP-loser-tree), lighedsbucket-kopi,
                      re-split, streaming-merge med NMERGE og flere niveauer
  output.{hpp,cpp}    sekventiel writer i bucket-rækkefølge, dobbeltbuffering, spill, -u
  check.{hpp,cpp}     parallel -c/-C
parallel-string-sorting/src/parsort.1
test/
  compare-gnu.sh      differentiel test parsort vs. GNU sort (cmp, byte-eksakt)
  fuzz.py             tilfældige data + optioner, delta-minimering (python3 -I)
  gen-data.c          deterministisk datagenerator (inkl. fjendtlige fordelinger)
  seekcheck.c         LD_PRELOAD-shim: tæller/forsinker ikke-sekventielle tilgange i TMPDIR
  compressors/        slow-compress.sh, failing-compress.sh, counting-compress.sh
  gnu-tests/          oversatte coreutils/tests/sort/*
  unit/               keyenc, splitters, bucket-skæring, record-split (ctest)
bench/
  bench.sh, plot.py   strong/weak scaling, ekstern throughput vs. diskbåndbredde
```

---

## 7. Teststrategi

1. **Differentiel test mod GNU sort, byte for byte** (`cmp`, exitkoder og stderr). Matricen er
   options × data × locale × trådantal (1, 2, 3, P) × sti (in-memory / ekstern) × `-S`
   (1M, 16M, 256M, så der opstår mange runs og mange buckets) × kompressor (ingen, `cat`, `gzip`,
   `zstd`) × antal `-T`-mapper (1, 3) × `--batch-size` (2, 16).
2. **Fuzzing:** NUL, ugyldig UTF-8, CR, tomme linjer, manglende sidste newline, dubletter, lange
   prefixer, tilfældige `-k/-t`, med tilfældigt lille `-S`. Delta-minimering. Køres natligt.
3. **Internt orakel og enhedstest:** PSS-sti ↔ komparatortilstand ↔ `std::stable_sort`. Test af
   nøglekodningen: `sign(memcmp(enc(a),enc(b))) == sign(gnu_compare(a,b))`, og ingen 0x00 før
   terminatoren. Test af bucket-skæring: alle records i bucket b ligger i [s_{b-1}, s_b), og
   lighedsbuckets er hele.
4. **Fjendtlige fordelinger for ekstern sortering:**
   - allerede sorteret og omvendt sorteret stdin (splittere fra første fyldning er så
     ubrugelige og tvinger re-split eller run-konkatenering);
   - alle linjer ens og 99 % ens;
   - Zipf;
   - to klynger;
   - en lang linje større end run-størrelsen;
   - `-u`/`-s` med mange lige nøgler, der går på tværs af runs (tjekker run-tie-break og første
     forekomst).
5. **Kompressortests:**
   - `cat`, `gzip`, `zstd`, `lz4`;
   - en *langsom* kompressor (wrapper med `sleep`/ratebegrænsning), der tjekker backpressure og
     at sorteringen ikke deadlocker;
   - en *fejlende* kompressor (exit 1 ved komprimering eller ved `-d`), der skal give exit 2 og
     ingen efterladte tmp-filer;
   - en ikke-eksisterende kompressor (fallback til ukomprimeret, som GNU);
   - en *tællende* kompressor, der logger samtidige instanser og verificerer `C_max` og
     NMERGE-grænsen;
   - lav `ulimit -n` og `ulimit -u`.
6. **Seek-test ("falsk langsom seek"):** `test/seekcheck.c` som LD_PRELOAD-bibliotek
   (eller `strace -f -e trace=lseek,pread64,pwrite64,read,write` med efteranalyse). Det følger
   hver fd i `$TMPDIR` og registrerer enhver tilgang, der ikke fortsætter fra forrige position.
   Hver registrering forsinkes med fx 20 ms og tælles. Kravet er **0 ikke-sekventielle tilgange i
   tmp** (output og input undtaget). Testen dækker kun parsorts egne fd'er; kompressorer skriver
   selv sekventielt via pipe.
7. **Kanttilfælde:** tom fil, én linje, `-o` = input i ekstern tilstand, ikke-eksisterende fil
   (exit 2), `ENOSPC` i én af flere `-T`-mapper (fejl og oprydning), SIGINT/SIGTERM midt i fase 1
   og fase 2 (ingen efterladte tmp-filer eller kompressorprocesser), output til en lukket pipe
   (SIGPIPE).
8. **Sanitizers:** ASan/UBSan/TSan med lille `-S`, så alle eksterne stier køres.
9. **Determinisme:** samme output uanset trådantal, `-S`, kompressor og antal `-T`.

## 8. Benchmark-plan

* **Datasæt:** (a) tilfældig ASCII med 20 tegn (designmålet); (b) URL'er/stier; (c) Zipf;
  (d) sorteret/omvendt; (e) numeriske kolonner (`-t, -k2,2n`); (f) UTF-8 (locale). Størrelser:
  RAM/4 (in-memory reference), 2×RAM, 10×RAM. På en maskine med 4 GB giver det 1, 8 og 40 GB (brugerens maskine, manuel kørsel). På
  maskinen med 128 kerner op til 1 TB. Desuden `/tmp/big1..3`.
* **Ekstern strong scaling:** fast input > RAM, P = 1, 2, 4, … 128. Rapportér T(P), speedup og
  effektivitet pr. fase (`--timing`: sampling, læs, sortér, skriv buckets, ventetid på
  kompressor, fase 2-læsning, merge, output).
* **I/O-loft for ekstern sortering:** mål sekventiel læse-/skrivebåndbredde for input-disk,
  `$TMPDIR` (pr. `-T`-enhed) og output-disk med `dd`/`fio`. Ideel tid er ca.
  (input + tmp_skriv + tmp_læs + output) / båndbredde, med tmp-volumen divideret med
  kompressionsfaktoren. Mål: **≥ 80 % af I/O-loftet**, når I/O er begrænsningen, og lineær
  CPU-skalering, når CPU er begrænsningen (locale, `-k`, kraftig kompression).
* **Kompressormatrix:** ingen, `cat`, `lz4`, `zstd -1`, `zstd -3`, `gzip -1` × P. Mål
  tmp-volumen, wall-tid og CPU-tid. Find det punkt, hvor kompression betaler sig (langsom disk
  og mange kerner).
* **`-T`-skalering:** 1, 2, 4 tmp-enheder.
* **Referencer:** GNU `sort --parallel=P -S M -T … --compress-program=…` med samme indstillinger,
  og baseline fra M0.
* **In-memory:** strong scaling som før (mål ≥ 3,5x på 4 kerner, ≥ 0,8·P op til 16 kerner for
  CPU-tunge tilfælde).
* **Værktøjer:** `perf`, `/usr/bin/time -v` (peak RSS skal være ≤ `-S` plus en konstant),
  `iostat` (verificér store sekventielle requests og ingen random I/O på tmp), `pidstat`
  (kompressor-CPU).

---

## 9. Risici og modtræk

| Risiko | Modtræk |
|---|---|
| Dårlige splittere (stdin med sorteret eller drivende fordeling) giver for store buckets | Run-konkatenering ved sorteret input, rekursiv re-split med reservoir-samples, sampling-pass for regulære filer, og eventuelt adaptiv forfining af splittere ved run-grænser (hierarkiske bucket-ID'er) som senere optimering. |
| Dubletter og én dominerende nøgle | Lighedsbuckets og min=maks-detektion: ren kopiering i run-rækkefølge, og ved `-u` kun én linje. Tie-break på run og indeks bevarer stabiliteten. |
| Mange tmp-filer (R·B) og fd- eller procesgrænser | Bucket-grupper, undermapper, `C_max` ud fra `getrlimit`, kun én åben fil pr. tråd i standardtilstand, NMERGE ved streaming-merge og flere niveauer. |
| Kompressorer bliver flaskehalsen eller stjæler CPU fra sorteringen | Hurtige kompressorer anbefales (lz4/zstd -1), `--compress-procs`, ventetid måles i `--timing`, bounded buffere giver backpressure på input og ikke på sorteringen. |
| Hukommelse: ping-pong-halvdele, pS5's shadow-array, nøglearena og ventende outputblokke | Budgetmodel, der medregner det hele. Spill af outputblokke langt fremme. Zero-copy hvor muligt. |
| Seriel outputskrivning | Er uundgåelig for én fil eller pipe. Holdes til ren sekventiel `write()` af store blokke. Måles mod skrivebåndbredden. |
| PSS antager NUL-terminerede strenge og er ustabil | NUL-fri kodning, radix9 til binære data, og indeks/run-tie-break. |
| Locale (`strxfrm`-størrelse, NUL, multibyte) | Hybrid-prefixnøgler, komparatortilstand som reference, rigtige locales på brugerens maskine (manuel kørsel). |
| Oprydning (tmp-filer og børneprocesser ved signal eller fejl) | Central registrering, signalhandler, `atexit`, kill og reaping af børn. Testet i §7.5–7.7. |
| Målemiljø (lokalt: 2 kerner, ingen locales, ingen Boost) | Korrekthed lokalt med lille `-S`. Skalering og I/O på brugerens maskine og den store maskine, kørt manuelt efter README. |

---

## 10. Konkrete første skridt

1. M0: `test/compare-gnu.sh` (byte-eksakt) og `test/seekcheck.c`. Kør begge mod den nuværende
   parsort: den chunk-baserede merge seeker (binær søgning med `pread` i tmp-filer), så
   seek-testen bør fejle, som forventet.
2. Baseline: GNU sort og nuværende parsort med `-S 64M` på 8 GB, med og uden
   `--compress-program=zstd`, pr. fase.
3. M1: port af GNU-optioner og `compare()` med `tlx::stable_parallel_mergesort`.
4. M2: in-memory PSS-stien med nøglearena og kodning. Den bruges som run-sorterer i M3.
5. M3–M5: ekstern kerne (bucket-filer, fase 2, writer), derefter kompressorer og robusthed.
