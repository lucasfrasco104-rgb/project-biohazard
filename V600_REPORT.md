# Build única 6.0.0 (2026-12-17 noite, programador)

Base: `exp/integra-fila-0516` @ `bb48507` (0.5.25-exp/code 66, verde
run 50183899899). Ordem do Eai: todos sem pausa, uma build só, versão
6.0.0, "ativar os outros, JIT deep FORA". Sem promessa de FPS: tudo
abaixo é hipótese, o teste no celular decide. **Sem push nesta etapa**
(upload só após revisor independente aprovar).

## Mecanismo

`android/native/android_main.c`: nova `defaults_on_600()`, chamada em
`SDL_main` logo após `env_from_property()` +
`black_screen_suspects_defaults()`. Cada gate entra com
`setenv(NAME,"1",0)` (overwrite=0): um `debug.re7recomp.env NAME=0`
explícito sempre vence — esse é o kill-switch individual de cada
gate, sem rebuild. Um commit por gate.

## Ativado por padrão (default novo = ON)

| Gate | Commit | O que faz | Kill-switch |
|---|---|---|---|
| `HP_TOPO` | `489a08c` | máscaras disjuntas big `0xc0`/workers `0x3c`/áudio-IO `0x03` (G99) | `HP_TOPO=0` |
| `HP_SPIN32` | `19baa17` | spin CS/SRW/evento cap 32 antes do futex | `HP_SPIN32=0` |
| `HP_ADPF_MULTI` | `f7d13bf` | ADPF `setThreads` protected+workers (cap 32, refresh 2 s) | `HP_ADPF_MULTI=0` |
| `HP_UCLAMP` | `77b2b99` | `sched_util_min` 768 nos workers, best-effort | `HP_UCLAMP=0` |
| `HP_SWAPCHAIN_MAX3` | `70bbfee` | cap image count 3 no presenter 2.6.9, MAILBOX intacto, piso `minImageCount` respeitado | `HP_SWAPCHAIN_MAX3=0` |
| `HP_NEON_COPY` | `57cfda9` | NEON memcpy/memset/memmove 17..4096 B (suspeita tela-preta) | `HP_NEON_COPY=0` |
| `HP_IO_CACHE` | `ea3f095` | pak LRU 64 MiB + save memcache 32 MiB (suspeita tela-preta) | `HP_IO_CACHE=0` |
| `HP_DIRCACHE` | `dcc2441` | stat/list cache TTL 250 ms (suspeita tela-preta) | `HP_DIRCACHE=0` |

Mais: `c612ce1` logs de defaults efetivos + limpeza do array vazio de
suspeitas; `8c8fb51` comentários de default em `hp_sched.h`/
`prepare_269.py`; bump `6.0.0`/code 67 no fim.

## Risco tela-preta (registrado, decisão do dono)

NEON/IO/DIRCACHE são suspeitas da tela-preta 0.5.15/0.5.16. Os
defeitos achados na auditoria foram corrigidos na 0.5.24, mas
**nenhuma das três rodou no celular desde então e o culprit nunca foi
isolado**. Ligar as três juntas (mais os 5 gates de escalonamento) na
mesma build perde o bisect um-por-vez: se voltar tela preta ou o
colapso mudar, a atribuição é via kill-switch `NAME=0` um por vez,
sem rebuild. Cache segue **v8**; v5/v8 não apagados; **sem cache v9**
(sem prova). `W64_JIT_DEEP`/direct-link continuam **OFF/FORA** por
ordem expressa (gate próprio no JIT, unset = off; não entram em
`defaults_on_600()`).

## Outros riscos

- TOPO: máscara dura pode prender classe em cluster saturado.
- ADPF multi + uclamp 768: boost/clock alto em ~25 workers A55 =
  calor/throttle possível. Uclamp pode ser negado pelo Android
  (EPERM/EINVAL logado, segue sem clamp).
- SPIN32: mais futex/wakeups se os holds duram 32..64 retries
  (contadores spin acq/futex no `[sys]` são a evidência).
- Swapchain cap3: provável no-op neste aparelho (log antigo image
  counts 7/8/8; se `minImageCount>3` o cap é pulado e logado).
- IO cache: até ~96 MiB de orçamento (64 pak + 32 save) com a RAM já
  apertada (~7% livre no log 0.5.23); memshed corta pak_cache sob
  pressão. Dircache: metadado até 250 ms velho é guest-visível.

## Compiler threads = 3: avaliado, NÃO ativado por padrão

Motivo técnico, não esquecimento: o Java (`Re7Activity`) sempre
injeta `HP_DXVK_ASYNC_THREADS` a partir da pref do launcher
(preset Mali = `"2"`, botão alterna 2|4), então mudar o default
nativo 2→3 seria **no-op no celular do Eai** — declarar "ativado"
seria falso. Ativar de verdade exigiria mexer em preset + ciclo do
botão + migração da pref já gravada (ou forçar no nativo por cima da
UI, mentindo no botão). Além disso a conf é boot-time: não dá pra
limitar o 3º thread ao loading, ele compete durante o gameplay —
justo na build em que TOPO confina workers em `0x3c` e ADPF/uclamp
ligam juntos, sujando a atribuição. Fica disponível já nesta build
via `debug.re7recomp.env HP_DXVK_ASYNC_THREADS=3` (a property roda
depois do Java e vence). Se o Eai quiser forçar 3 como default, é um
item próprio (preset/ciclo/migração) na próxima.

## Fora desta build (sem prompt detalhado / sem prova)

- **'global', 'JIT extremo', 'pacote 30fps'**: os prompts detalhados
  não chegaram a este coordenador; escopo não inventado. Entram
  quando os prompts chegarem.
- JIT-deep/direct-link: FORA por ordem expressa.
- Cache v9 / apagar v5/v8: sem prova, não feito.
- Compiler threads=3 default: avaliado acima, não ativado.

## Regras intactas (conferido no diff `bb48507..HEAD`)

ResizeBuffers/resolução/SurfaceView/`re7.exe` intocados (swapchain
cap3 MAILBOX já autorizado na 0.5.25; aqui só o gate liga por
padrão); `samplerLodBias=0.00` (`lod_bias = 0.0`);
`useEarlyDiscard=False` no Mali; GPL off/`gplAsyncCache=False`;
VRAM 1800; `minSwapchainLatency=False` no Mali.

## Linhas de log pra conferir no celular

- `[6.0.0] defaults effective: HP_TOPO=1 HP_SPIN32=1 HP_ADPF_MULTI=1 HP_UCLAMP=1 HP_SWAPCHAIN_MAX3=1 ...`
- `[tela-preta] suspects effective: W64_JIT_DEEP=0(unset) ... HP_NEON_COPY=1 HP_DIRCACHE=1 HP_IO_CACHE=1 ...`
- `[affinity] role=.. mask=.. topo=on(HP_TOPO=1)`, `[spin] cap=..`,
  `[adpf] multi setThreads n=.. rc=..`,
  `[uclamp] workers util_min=.. rc=.. errno=..`,
  `Presenter: swapchain image count min=.. requested=.. final=.. max3=on(...)`,
  `[io-cache] save_memcache=on ... pak_cache=on ...`,
  `[wave13 neon-copy] ops .. bytes ..`

## Testes locais (sem build APK; prova de build é o CI)

- `tools/audit_clean_tree.py`: PASS (228 files) antes de cada commit.
- `tools/test_sched.c` (ASan/UBSan): PASS.
- `tools/test_wave13.c` (ASan/UBSan): ALL WAVE13 TESTS PASSED.
- `tools/test_io_cache.c`: ALL OK.
- Harness extraindo `defaults_on_600()` real do arquivo: kill-switch
  `=0` preservado, demais `=1`, `W64_JIT_DEEP` intocado. PASS.
- `prepare_269.py` py_compile PASS. `android_main.c` não compila no
  host (SDL3 ausente) — mudança é C trivial revisável no diff.
