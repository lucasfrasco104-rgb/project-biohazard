# Wave13 — itens 3 e 6 (local, sem subir)

Base `d0bca4c`, branch `exp/new-opt-wave13`, worktree `~/workspace/re7-wave13`.
Sem commit/push/build/upload. Sem bump: continua `0.5.13-exp`/54.
FPS **não provado** — nada aqui foi medido no celular.

Fora desta wave (registrados, não implementados): itens **1, 2, 4, 5, 7**.
Nada de waves anteriores foi recriado (memcache de save, LRU de pak e
coalescência de leituras seguem nas branches próprias).

Regras absolutas respeitadas: sem ResizeBuffers/swapchain/resolução/
SurfaceView, sem patch em `re7.exe`, VRAM 1800 / `gplAsyncCache=False` /
`minSwapchainLatency=False` / ADPF / MP4 AMediaCodec / `mali_crash_log.txt`
intactos (nenhum desses arquivos/trechos foi tocado).

## Item 3 — cache curto invalidável de listagem/existência

Arquivo novo: `runtime/src/hp_wave13.h` (header próprio, sem redeclarar
nada de `w64.h`; estado do cache num único TU via `HP_W13_CACHE_IMPL`,
definido só em `k32_file.c` e no harness).

O que é cacheado (só metadado, nunca conteúdo — save incluído):

- `stat()`/`lstat()` positivo **e** negativo (só `ENOENT`/`ENOTDIR`;
  outros erros nunca são cacheados), chave = host path exato + tipo
  (stat ≠ lstat), teto de 256 entradas com evicção LRU, caminhos
  ≥512 bytes passam direto pro syscall.
- Listagem de diretório (nomes + stat de cada entrada) para
  FindFirstFile/FindNextFile: snapshot privado por enumeração, teto de
  8 diretórios × 256 entradas; diretório maior, nome longo demais ou
  `opendir` falhando → cai no caminho antigo de streaming `readdir`
  sem mudança de semântica (inclui `.`/`..` como o `readdir`).
- TTL padrão **250 ms** (`HP_DIRCACHE_TTL_MS`, clamp 0..2000; 0 desliga
  a leitura do cache). Existência nunca é servida além do TTL.
- Thread-safe: um mutex, syscall fora do lock, contador de geração —
  um stat em voo durante uma invalidação não reinsere o resultado
  pré-mutação. Tombstones mantêm as cadeias de probe da tabela hash.

Onde foi ligado (código real, `k32_file.c`):

- `GetFileAttributesW/A` e `GetFileAttributesExW` (via `fill_attr_data`).
- Stat por entrada de FindFirst/FindNext (snapshot) e de
  `NtQueryDirectoryFile` (a paginação `telldir/seekdir` dele ficou
  intacta; só o stat por entrada, que era o custo FUSE, é cacheado).
- Os `lstat()` que o próprio `w64_host_path()` faz em **toda** tradução
  de caminho: `ci_resolve()` (inicial + por componente) e a sonda do
  `game_overlay`.

Invalidação nas nossas mutações (`hp_w13_invalidate_path`: apaga stat/
lstat do caminho, entradas abaixo dele, a listagem do pai e a dele):

- `open_file` com escrita/`O_CREAT`/`O_TRUNC` (caminho final **e** o
  original quando há redirect pro overlay, cobrindo o copy-on-write);
- `WriteFile` com `n>0`, `SetEndOfFile`, `CreateFileMappingW` quando
  estende via `ftruncate`, delete/rename via `SetFileInformationByHandle`;
- `CreateDirectoryW`/`RemoveDirectoryW`/`DeleteFileW/A`/`MoveFileExW`/
  `CopyFileExW`/`CopyFileW`/`ReplaceFileW`/`GetTempFileNameW`,
  `mkdirs_for` (só quando cria de fato), `settings_defaults`;
- save via Steam (`steam.c`): `FileWrite`, `FileWriteAsync`
  (rename `.tmp`→final) e `FileDelete` invalidam o caminho do save.

Deliberadamente **sem** cache (stat/access fresco mantido): checagens
de disposição do `open_file`, existência no `CreateDirectoryW`, destino
de Move/Copy, `FileExists`/`GetFileSize`/`GetFileTimestamp` do Steam
(metadado de save que o jogo usa pra decidir), `fstat` em handle aberto,
e os probes de `ue5_compat.c`/`ucrt.c` (`PathFileExistsW`, `_access`,
`_stat` do CRT guest — esses ainda se beneficiam do cache dentro do
`w64_host_path`). Escritas de outros TUs não ligadas (ex.: seeding de
config no `android_main.c`, fontes) ficam limitadas pelo TTL de 250 ms.

Kill-switch: `HP_DIRCACHE=0` restaura exatamente os syscalls antigos.
Telemetria rate-limited: no máximo 1 linha `[wave13 dircache]` a cada
10 s e só após ≥1024 lookups novos (hit/miss/list/inval/TTL).

Custo conhecido: cada `WriteFile` invalida com varredura limitada
(256 entradas + 8 listagens) sob mutex — pequeno perto do syscall FUSE
que a própria escrita já faz, mas é custo novo por escrita.

## Item 6 — caminhos NEON alinhados p/ cópias/preenchimentos médios

Alvo com evidência: o fast-path guest `memcpy`/`memset`/`memmove` em
`w64_jit.c` (comentário existente: CRT/libm/sync ≈40% do CPU ativo) só
inlineava ≤16 B e chamava libc no resto; `ucrt.c` sempre chamava libc.
Não há outro alvo quente nosso de cópia média: as cópias internas do
runtime são pequenas (headers/structs) ou grandes (buffers de arquivo
64 KiB, onde libc já é o caminho certo).

Implementação (`hp_wave13.h`, helpers inline, sem estado):

- Faixa média **17..4096 B**: NEON 64 B/iteração (4× `uint8x16`,
  `vld1q/vst1q` não-alinhado — AArch64 NEON não faulta em memória
  cacheável normal), cauda com bloco sobreposto em `n-64` (17..63 B:
  dois blocos de 16 B em `0` e `n-16`). Evita a chamada PLT e o
  dispatch tamanho/alinhamento da libc.
- ≤16 B continua como estava (inline existente no JIT); >4096 B vai
  pra libc (prefetch/streaming dela ganha).
- Overlap: `memcpy` com overlap (UB na libc) recebe semântica de
  `memmove` em vez de corromper. `memmove` só usa NEON se os ranges
  são disjuntos ou `|dst-src| ≥ 64` (prova do bloco/cauda no header);
  overlap colado cai na libc. Direção pra trás implementada p/ `dst>src`.
- Ligado no fast-path do `w64_jit.c` (memcpy/memset/memmove) e nos
  dispatch de `ucrt.c`. Fora de AArch64/NEON, fallback libc puro.
- Kill-switch: `HP_NEON_COPY=0` = libc em tudo. Telemetria
  rate-limited no JIT: 1 linha `[wave13 neon-copy]` a cada 8192 ops
  médias (ops/bytes acumulados, atômicos relaxed só no caminho médio).

Ressalva honesta: **não está provado** que isso ganha da `memcpy` da
bionic (ifunc NEON) nesses tamanhos no A76/A55 — pode ser neutro. A
faixa é limitada, o kill-switch é exato, e a telemetria mostra se o
caminho médio é mesmo frequente antes de qualquer conclusão.

## Testes

- Harness `tools/test_wave13.c` (ASan+UBSan, gcc host;
  `ASAN_OPTIONS=detect_leaks=0` porque o LeakSanitizer não roda sob o
  ptrace deste ambiente — as listagens cacheadas seguram mallocs por
  desenho): **ALL WAVE13 TESTS PASSED**.
  - Cache: hit positivo com rewrite externo invisível até invalidar;
    negativo idem com criação externa; expiração por TTL (40 ms);
    `HP_DIRCACHE=0` sempre fresco; stat≠lstat em symlink; invalidação
    por prefixo (pai derruba filhos); listagem cacheada + invalidação
    pela criação no pai; diretório inexistente e diretório >256
    entradas → fallback NULL; 8 threads × 2000 stat/invalidação/
    snapshot sem erro.
  - Cópia: tamanhos 0..8192 (incl. fronteiras 16/17, 63/64/65,
    4095/4096/4097), alinhamentos dst/src variados, canários em volta
    do destino, sweep denso 0..600, overlap memmove/memcpy com shifts
    −160..+160 vs `memmove` da libc, `HP_NEON_COPY=0`.
  - No host x86_64 os helpers caem no fallback libc (mesma semântica);
    o código NEON em si foi compilado p/ aarch64 com clang
    (`--target=aarch64-linux-gnu`, headers stub mínimos) e o objeto
    mostra `ldr/str q` + `dup v0.16b` — ou seja, compila e gera NEON,
    mas **não foi executado** em ARM (sem qemu/toolchain aarch64 aqui).
- Syntax com headers reais (`gcc -fsyntax-only -Wall
  -DW64_LAZY_JIT=1 -Iruntime/include -Iruntime/src`): `k32_file.c`,
  `steam.c`, `ucrt.c`, `w64_jit.c` — limpos.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver saída
  na entrega ao agente pai.

## Arquivos

- Novo: `runtime/src/hp_wave13.h`, `tools/test_wave13.c`,
  `NEW_OPT_WAVE13_REPORT.md` (este).
- Alterados: `runtime/src/k32_file.c`, `runtime/src/steam.c`,
  `runtime/src/ucrt.c`, `runtime/src/w64_jit.c`.
- Nenhum bump de versão, nenhum commit/push/build/upload.
