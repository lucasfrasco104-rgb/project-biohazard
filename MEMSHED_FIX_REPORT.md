# MEMSHED_FIX — item 6: liberação real sob pressão (<12% MemAvailable)

Base: `92e34ba` (item 5). Commit local, sem push/CI/bump (upload só ao fim da fila).

## Auditoria — por que o log 0.5.22 mostrou freed=0 nos 3 passos

MemAvailable 8%, 3 passos, `freed=0` em todos. Causas provadas no código:

1. **Passo 1 (audio pool)**: pool capado em 64 KiB (`HP_APOOL_MAX_BYTES`), objetos de dezenas de bytes — vazio ou quase sempre.
2. **Passo 2 (MF pool + WASAPI stage)**: MF só retém buffers durante cutscene (cap 16 MiB); stage só libera se >64 KiB e sem GetBuffer ativo. Em gameplay, ambos ~0.
3. **Passo 3 (heap-purge)**: `freed` era **fixo 0 no código** — `mallopt(M_PURGE)` rodava sem medir nada. Telemetria falsa.
4. **Os buffers grandes próprios nunca eram liberados**: cache de save do Steam (`steam.c` RS cache, ligado por padrão, ~5,5 MiB reais, até 4×16 MiB), pool file/find do `k32_file.c` (~90 KiB), e o pak_cache.
5. **pak_cache está OFF por padrão** (`HP_IO_CACHE=0`, suspeito tela-preta 0.5.15/16) — não havia o que liberar e ele **não foi reativado** aqui.
6. **Passos esgotados = fim**: com pressão sustentada (8% por minutos, nunca recupera >18%), os 3 passos rodavam uma vez e nunca mais, mesmo com pools/caches reenchendo.

## Implementação (só buffers próprios inativos/recriáveis)

- **Passo 1**: audio pool + `hp_fileobj_pool_shed()` (todos os structs retidos, incl. floor do wave4) + `hp_prefetch_shed()` (cancela a thread one-shot de prefetch se ainda rodando — checado por chunk/arquivo/categoria/coleta; se já terminou, loga estado e 0 bytes, sem inventar número).
- **Passo 2**: MF pool + WASAPI stage + `hp_steam_rs_shed()` (libera todos os slots, bump de geração cancela fill em voo, free sob o mesmo mutex que o hit copia) + `hp_io_cache_shed(25)`:
  - pak_cache **só se ativo** (bisect `HP_IO_CACHE=1`): encolhe para 25% do orçamento liberando blocos LRU + buffers retidos de slots invalidados (invalidação mantinha o buffer alocado), e instala **cap dinâmico** que impede refill de voltar a crescer sob pressão. Recuperação >18% chama `hp_io_cache_shed_restore()` e o orçamento configurado volta a valer.
  - save memcache do io_cache: drop total + bump de geração.
  - Com `HP_IO_CACHE=0` (padrão): libera 0, loga `pak off by default, not re-enabled`, nada é reativado.
- **Passo 3**: purge **medido** — RSS próprio (`/proc/self/status` VmRSS) antes/depois de `mallopt(M_PURGE)` + `malloc_trim` fraco (bionic/Scudo não exporta, precedente `re2_compat.c`; NULL = pulado). Loga rc dos dois e delta assinado; `freed` = delta positivo. Delta é estimativa medida (outras threads mexem no RSS), rotulado como tal no log.
- **Re-arm** (só `HP_MEMSHED_REAL=1`): pressão sustentada abaixo do low por 60 s após esgotar os passos rearma os 3 passos (gradual, 1 por tick de 2 s) — libera o que reencheu. Banda de histerese não rearma; recuperação >high encerra e restaura o cap. Com `HP_MEMSHED_REAL=0` não há re-arm (passos antigos 1× por episódio, bisect exato). Pause também restaura o cap antes do reset do estado (senão o cap encolhido grudava a sessão inteira, pois o reset apaga `in_pressure` e a recuperação nunca disparava pós-resume).
- **Telemetria**: cada alvo loga seus bytes reais; o passo loga `freed` total + breakdown `parts a+b+c+d` + RSS antes/depois + MemAvailable.
- **Kill-switches**: `HP_MEMSHED=0` (tudo, já existia), `HP_MEMSHED_REAL=0` (volta aos 3 passos antigos exatos, p/ bisect). Thresholds `HP_MEMSHED_LOW_PCT/HIGH_PCT` intactos (12/18).

## Segurança

- Nunca toca: alocações guest ativas (VirtualAlloc/heap do jogo), arena JIT, pipelines DXVK, buffers de áudio/MF em uso, resolução/ResizeBuffers/swapchain, `re7.exe`, `samplerLodBias=0.00`, `useEarlyDiscard=False`, VRAM 1800, `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF, MP4, `mali_crash_log.txt`, frame generation (off), TSO (fora).
- Frees sempre sob o mesmo mutex que os leitores copiam (steam RS, pak LRU, pools) ou fora do lock após detach (fileobj). Fill de pak em voo tem buffer privado; o cap recusa o insert se já estourou.
- Sem madvise em páginas alheias: purge é só do heap próprio via allocator.

## Testes (host, ASan/UBSan)

- `test_wave3`: re-arm (não antes de 60 s, não na banda de histerese, sim sustentado <low) + suíte antiga — **passou**.
- `test_io_cache memshed` (`HP_PAK_CACHE_MB=4`): enche >25%, shed libera bytes reais (log: `pak_blocks 13->4 cap=1 MiB freed=2365325`), cap impede regrowth com leituras corretas (conferidas vs pread), restore volta a cachear, save dropado e fill velho não ressuscita — **passou**.
- `test_io_cache` default / `HP_IO_CACHE=0` (shed=0, nada reativa) / `paksmall` / `pakoff` — **passou**.
- Syntax-check `prefetch.c`, `steam.c`, `k32_file.c` — ok. `android_main.c` não compila no host (SDL/Android); prova é o CI da fila.
- `python3 tools/audit_clean_tree.py` — **AUDIT PASS**.

## Honestidade / limites

- Sem promessa de FPS: isto devolve RAM própria sob pressão; se o colapso é CPU/present, não muda FPS. O teste no celular decide.
- Expectativa realista no cenário do log (pak off): passo 2 libera ~5,5 MiB do Steam RS (+ MF/stage se houver), passo 1 dezenas de KiB, passo 3 o que o Scudo devolver (medido no log). É alívio real, não milagre: o grosso da RAM é guest/DXVK, intocado de propósito.
- Prova no aparelho: linhas `[wave3] memshed step … parts … rss …`, `[steam] rs_memcache memshed shed`, `[io-cache] memshed shed …`, `[prefetch] memshed: …` no runtime.log.
