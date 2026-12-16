# IO cache report — exp/io-lru-cache-fuse (local, sem push/build/upload)

Base: `d0bca4c` (0.5.13-exp/54), worktree isolado `~/workspace/re7-io-lru`.
Sem bump de versão (branch experimental local). Nada de
ResizeBuffers/swapchain/resolução, nada de `re7.exe`, VRAM1800 /
gplAsyncCache=False / minSwapchainLatency=False / ADPF / mali_crash_log
intactos (nenhum arquivo de config/launcher foi alterado).
`android/native/prefetch.c` não foi tocado: os orçamentos WILLNEED atuais
ficam como estão; o "prefetch leve sob demanda" aqui é só o fill de bloco
inteiro do cache .pak (ver abaixo).

## Rodada de correção (revisor reprovou com 5 bloqueantes)

1. **Mmap gravável**: `view_t` agora guarda `path/dev/ino/writable`.
   `FlushViewOfFile_` (endereço pode ser interior à view) e
   `UnmapViewOfFile_` (antes e depois do `munmap`) invalidam os caches
   da view gravável; antes só o `MapViewOfFile_` invalidava, deixando
   janela para um refill cachear dado pré-escrita. O `ftruncate` que
   cresce o arquivo em `CreateFileMappingW_` também invalida antes e
   depois, por dev/ino conhecido. Sem `msync` novo: escrita MAP_SHARED
   já está no page cache que um refill leria; durabilidade não mudou.
2. **Delete/rename por identidade conhecida**: invalidação de mutação
   (`hp_io_cache_invalidate_mutation`) usa dev/ino do handle aberto ou
   capturado **antes** da mutação, antes e depois dela — o "depois"
   acerta os blocos certos mesmo com `stat(path)` falhando (unlink,
   rename-over). Se um `.pak` é mutado com identidade desconhecida
   (stat falhou), a geração é bumpada e **todos** os blocos pak caem
   (`hp_pakcache_invalidate_unknown`), nunca silêncio com bloco velho.
   Aplicado a DeleteFileW/A, MoveFileExW, CopyFile(W/Ex), ReplaceFileW,
   FileDispositionInfo, FileRenameInfo (origem e destino antigo),
   CloseHandle/NtClose de handle gravável, SetEndOfFile, WriteFile,
   open-truncate, cópia COW do overlay e mmap gravável.
   Custo honesto: over-invalidação — ex. DeleteFile de `.pak`
   inexistente ou CopyFile para destino `.pak` novo derruba o cache
   pak inteiro uma vez. Correto, só frio.
3. **Kill-switch restaura o caminho antigo de verdade**:
   `HP_SAVE_MEMCACHE=0`/`HP_IO_CACHE=0` → `steam_read_slice()` original
   (fopen+fseek+fread do pedaço pedido), sem ler o arquivo inteiro, sem
   fill, sem log de cache. Arquivo maior que o orçamento/cap
   (`hp_savecache_should_fill`, ex. `HP_SAVE_MEMCACHE_MB=1` com save de
   5,4 MiB) também cai no slice-read, sem whole-read nem fill-skipped
   repetido. `HP_PAK_CACHE=0` (ou orçamento < 4 blocos) → ReadFile volta
   ao `pread`/`read()` originais, **sem lock sequencial nenhum**; o gate
   é `hp_pakcache_enabled()` em `ReadFile_`.
4. **Lock sequencial por handle**: `fobj_t.seq_mu`, um mutex por handle
   aberto; posição→leitura cacheada→avanço atômicos só para aquele
   handle (`hp_pakcache_read_sequential`). Handles/arquivos diferentes
   não serializam mais atrás de um lock global durante I/O.
   `SetFilePointer(Ex)` de handle pak também usa o mesmo mutex.
5. **Dedup com scan completo + bloco parcial que cresce**: o insert
   varre as 4 vias procurando entrada existente **antes** de escolher
   slot (antes parava na primeira via inválida e duplicava a entrada
   quando havia buraco antes dela). Bloco parcial de EOF é inserido com
   `valid_len` exato; se o arquivo crescer e um fill posterior ler mais
   bytes, a entrada existente é atualizada no lugar (`valid_len` cresce,
   contador `updates` no summary), sem duplicata sombreando.

Mais: logs `fill`/`fill-dropped`/`fill-skipped` com rate-limit (primeiros
64 de cada tipo, depois 1/256), igual a hit/invalidated. Este relatório
foi corrigido onde afirmava mais do que o código fazia (lock global,
kill-switch, dedup, memória "que o page cache seguraria").

## O que mudou

Novo módulo `runtime/src/io_cache.{c,h}` (entra sozinho no build:
`android/native/CMakeLists.txt` faz GLOB de `runtime/src/*.c`, e
`tools/build_host_lazy.sh` idem — nenhum CMake precisou mudar). Não
inclui `w64.h` (só declara `w64_log`, igual ao `prefetch.c`), então
compila e testa no host isolado.

### 1. Memcache de save (RemoteStorage)

- `runtime/src/steam.c`: `FileRead` (k=1) e `FileReadAsync` (k=3) passam
  por `steam_read_cached()`. Miss lê o arquivo inteiro uma vez
  (data000.bin ~5,4 MiB, data00-1.bin ~57 KiB) e faz fill; hit serve
  qualquer offset da RAM. Desligado ou arquivo > orçamento/cap de
  16 MiB → slice-read original. Semântica: inexistente → `FileRead`
  retorna 0 / `FileReadAsync` er=9; curto/EOF → er=1 com `got` menor.
- Invalidação imediata em `FileWrite` (k=0), `FileWriteAsync` (k=2) e
  `FileDelete` (k=6), **antes e depois** da operação em disco. O cache
  nunca é populado a partir do buffer de escrita.
- Anti-ressurreição: geração global; fill só insere se a geração não
  mudou desde antes da leitura em disco; dedup no insert; leitura
  curta/tornada não faz fill.
- Limites: 4 slots LRU, teto 16 MiB/arquivo, orçamento total default
  32 MiB (`HP_SAVE_MEMCACHE_MB`, clamp 0..64). Uso real esperado ~5,5 MiB.
- Defesa em `k32_file.c`: escrita/truncate/delete/rename/copy/close de
  handle gravável/mmap gravável (map/flush/unmap) num caminho que parece
  save (`steam_saves/`, `data*.bin`, `win64_save*`) também invalida
  (match exato ou por basename). `GetFileSize`/`FileExists` continuam
  indo ao disco. `FileForget` não invalida (não muda conteúdo).

### 2. Cache LRU de blocos .pak

Caminho real: `KERNEL32!ReadFile` → `ReadFile_` em `k32_file.c`
(`pread` com OVERLAPPED, `read` sequencial sem). É aí que o hook está,
gateado por `hp_pakcache_enabled()`:

- `open_file()` marca handle read-only de `*.pak` como elegível e guarda
  `dev/ino/file_size` do `fstat`. Handle gravável nunca usa o cache.
- Overlapped serve via `hp_pakcache_read()`; sequencial via
  `hp_pakcache_read_sequential()` sob o mutex do próprio handle.
  Erro de I/O real retorna -1 com `errno` preservado, como antes.
- Estrutura: blocos de 256 KiB, set-associative 4 vias, LRU por tick,
  chave `(dev, ino, bloco)`. Orçamento default **64 MiB**
  (`HP_PAK_CACHE_MB`, clamp 0..128; 0 ou <1 MiB desliga). Tabela de
  slots alocada na primeira leitura elegível; buffers de bloco são
  alocados sob demanda e **retidos** após eviction/invalidação para
  reuso — ou seja, depois de aquecido o heap retido pode ficar perto do
  orçamento mesmo com poucos blocos válidos (o `cached=` do summary
  conta só blocos válidos, não o heap retido).
- Miss lê o bloco inteiro fora do lock (prefetch leve sob demanda do
  resto do bloco) e insere sob lock com scan de dedup completo,
  update de `valid_len` se o arquivo cresceu e checagem de geração.
- Admissão conservadora: só leituras ≤ 1 MiB fazem fill
  (`HP_PAK_CACHE_ADMIT_KB`, default 1024; 0 = admite tudo). Leitura
  grande consome hits mas não evicta o cache com dado de passagem única.
  Leitura que passa do tamanho visto na abertura (probe de EOF / arquivo
  cresceu neste handle) cai em `pread` direto, semântica exata; o update
  de `valid_len` acontece quando um handle com o tamanho novo lê a
  região crescida.
- Invalidação de blocos em toda mutação conhecida (lista no item 2 da
  rodada de correção), por dev/ino conhecido, com bump de geração.

**Limite honesto — caminhos que furam o cache .pak**:

- `MapViewOfFile` de `.pak`: mmap não passa por `ReadFile`. Não dá para
  cachear sem trocar o mapeamento por cópia (mudaria semântica/endereço).
  Cada mapeamento de `.pak` loga `[io-cache] pak mmap bypass ...`
  (primeiros 8, depois 1/256, só com cache ligado), para o log no
  aparelho provar se o jogo usa mmap ou ReadFile para o pak. Mmap
  **gravável** invalida (map/flush/unmap); mmap de leitura não é servido
  pelo cache.
- UCRT `fread` (`ucrt.c`, `FILE*` sem caminho retido) e `_read`
  (`ue5_compat.c`, fd sem caminho): furam, e mutações por esses caminhos
  também não invalidam. Interceptar exigiria registro FILE*→caminho e
  brigar com o buffering do stdio; ficou de fora e documentado.
- Não há `NtReadFile` implementado no runtime; se o jogo chamasse, já
  falharia antes desta mudança.
- Mutação externa ao processo (outro app, restore de backup com o jogo
  aberto): não detectável; cache serve o antigo até a próxima mutação
  conhecida. Kill-switch cobre.

### 3. Logs (runtime.log via w64_log)

Rate-limit em tudo que pode repetir: hit/invalidated/fill/fill-dropped/
fill-skipped logam os primeiros 64 de cada tipo e depois 1/256; pak só
loga summary periódico (a cada 2048 leituras elegíveis), invalidação com
blocos removidos e bypass de mmap limitado. Summary também no
`SteamAPI_Shutdown`. Linhas para validar no aparelho:

```
[io-cache] save_memcache=on budget=32 MiB per_file=16 MiB slots=4 pak_cache=on budget=64 MiB block=256 KiB ways=4 admit<=1024 KiB
[steam] memcache fill data000.bin len=... evicted=0 cached_total=... gen=...
[steam] memcache hit data000.bin off=0 want=... got=... entry=... bytes_saved_total=...
[steam] memcache invalidated data000.bin why=FileWriteAsync-begin existed=1 gen=... bytes_saved_total=...
[io-cache] pak invalidated ino=... blocks=... why=UnmapViewOfFile-write-done gen=...
[io-cache] pak invalidated UNKNOWN-id blocks=... why=... (stat failed; dropped all pak blocks)
[io-cache] pak mmap bypass #1 re_chunk_000.pak len=...   <- se aparecer, pak é mmap, cache não pega
[io-cache] pak summary why=periodic-2048-reads enabled=1 reads=... hit_blocks=... miss_blocks=... hit_rate=..% fills=... updates=... ... bytes_saved=... cached_blocks=... cached=.. MiB budget=64 MiB
[steam] memcache summary why=steam-shutdown enabled=1 hits=... misses=... fills=... dropped_gen=... bytes_saved=... entries=... cached=... B
```

Kill-switches (lidos uma vez, no primeiro uso — setar antes da primeira
leitura de save/pak): `HP_IO_CACHE=0` (ambos), `HP_SAVE_MEMCACHE=0`,
`HP_PAK_CACHE=0`, `HP_SAVE_MEMCACHE_MB`, `HP_PAK_CACHE_MB`,
`HP_PAK_CACHE_ADMIT_KB`. Desligado = caminho original (item 3 acima),
não "cache que lê tudo e descarta".

## Orçamento de memória

Pior caso default: 32 MiB (save, uso real ~5,5) + 64 MiB (pak) de heap
**anônima**, alocada sob demanda e retida depois de aquecida. Heap
anônima não é reclamável como page cache: compete com o jogo e com o
LMK. A troca é essa memória por não recruzhar o FUSE em leitura
repetida; se compensa, só o teste no aparelho diz. O clamp impede
passar de 128 MiB de pak mesmo com env errada. Sob pressão:
`HP_PAK_CACHE_MB=32` ou `HP_PAK_CACHE=0` sem rebuild.

## Riscos

- **Pressão de memória/LMK**: heap extra pode competir com o jogo.
  Mitigado por orçamento pequeno + kill-switch, não medido.
- **Hit rate real desconhecido**: se o pak for lido em streaming de
  passagem única ou via mmap/UCRT, o cache só custa memcpy de fill.
  O summary (`hit_rate`, `bytes_saved`, `mmap_bypass`) decide.
- **Cópia sob lock**: hit copia até 256 KiB segurando o mutex do pak;
  fill lê fora do lock. Contenção improvável, não medida. O lock
  sequencial por handle serializa leitores do **mesmo** handle durante
  o I/O (necessário para a posição), não handles diferentes.
- **Over-invalidação**: identidade desconhecida de `.pak` derruba todos
  os blocos pak (correto, frio). Se algum caminho quente fizer isso com
  frequência, o summary mostra `invalidations` subindo e hit rate baixo.
- **`file_size` do pak é snapshot da abertura**: leitura além dele cai
  em pread direto (correto); bloco parcial só atualiza `valid_len`
  quando um handle com tamanho novo lê a região crescida.
- Env lida uma vez: trocar env com o processo vivo não reconfigura.

## O que NÃO foi provado

- **FPS: nada.** Nenhum ganho de FPS é afirmado. Isto ataca custo de I/O
  repetido via FUSE (load/menu/autosave/releitura de asset), não o
  gargalo de tradução/GPU.
- Build Android/APK: não rodou (regra: sem build/upload). Só sintaxe
  host dos arquivos alterados + teste unitário host. Prova de build
  continua sendo CI, e o wiring de `k32_file.c`/`steam.c` (view_t,
  gates, mutex por handle) é verificado por sintaxe + inspeção; o teste
  unitário cobre a lógica em `io_cache.c` que esses sites chamam, não
  os sites Win32 em si.
- Comportamento no aparelho: hit rate, se o pak vem por ReadFile ou
  mmap, pressão de memória, e se `bytes_saved` compensa — tudo depende
  do runtime.log de um teste real.

## Testes locais rodados (rodada de correção)

```
gcc -fsyntax-only -Wall -Wextra runtime/src/io_cache.c                  OK
gcc -fsyntax-only -Wall -Wextra -Iruntime/include -Iruntime/src \
    runtime/src/k32_file.c runtime/src/steam.c runtime/src/io_cache.c   OK
    (único warning pré-existente: cpu64.h op_shl sign-compare)
gcc -O1 -g -Wall -Wextra -pthread -Iruntime/src \
    tools/test_io_cache.c runtime/src/io_cache.c -o /tmp/test_io_cache
/tmp/test_io_cache
    save basic ok / pak basic ok / mutation invalidate ok /
    pak growth ok / sequential per-handle ok / stress ok / ALL OK
HP_SAVE_MEMCACHE_MB=1 /tmp/test_io_cache lru          save lru ok
HP_PAK_CACHE_MB=1     /tmp/test_io_cache paksmall     pak small dedup ok
HP_SAVE_MEMCACHE=0    /tmp/test_io_cache saveoff      ALL OK (saveoff)
HP_PAK_CACHE=0        /tmp/test_io_cache pakoff       ALL OK (pakoff)
HP_SAVE_MEMCACHE_MB=1 /tmp/test_io_cache smallbudget  ALL OK (smallbudget)
/tmp/test_io_cache lograte   log rate ok fill=65 dropped=65 skipped=65
HP_IO_CACHE=0 /tmp/test_io_cache                      ALL OK (disabled)
ASan+UBSan (default + paksmall)                       OK
TSan setarch -R (default)                             OK, 0 warnings
python3 tools/audit_clean_tree.py                     (ver reporte)
git diff --check                                      (ver reporte)
```

Cobertura nova por bloqueante: (1) mmap gravável com flush e unmap
invalidando pak e save, refill vendo os bytes novos; (2) delete com
identidade capturada invalidando depois do unlink, e path `.pak` já
sumido bumpando geração e zerando blocos; (3) modos saveoff/pakoff/
smallbudget provando os gates que restauram slice-read/read originais;
(4) handles independentes com posições independentes + 4 threads no
mesmo handle recebendo 400 chunks disjuntos exatamente uma vez;
(5) crescimento de bloco parcial atualizando `valid_len` (hit posterior
na região crescida mesmo após mutação externa) e, com 1 set, buraco
antes da entrada existente sem duplicata (`updates+1`, `fills` igual,
`cached_blocks=1`). Rate-limit: 300 de cada linha viram 65.
