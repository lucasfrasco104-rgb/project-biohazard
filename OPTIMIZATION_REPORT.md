# RE7 — sessão autônoma pós-0.5.17 (programador; revisão independente depois)

Data: 2026-12-16. Clone: `~/workspace/re7-integra2`, branch
`exp/integra-fila-0516`, base `2b5834b` = 0.5.17-exp/code 58.
Autorização relatada pelo agente pai: build pronta pode subir com bump
único após revisão; **nesta etapa não há push nem bump** (bump único
0.5.18/59 só na etapa separada pós-revisão).

## Regras absolutas (vencem qualquer item do prompt)

- Nunca tocar ResizeBuffers/CreateSwapChain/resolução interna/
  SurfaceView/buffer count. **Bug C recusado** por essa regra do Eai
  (2026-12-15): não implementado, não testado, não contornado.
- Nunca modificar `re7.exe`. Manter VRAM 1800,
  `dxvk.gplAsyncCache=False` (Mali 2.6.9), `dxvk.minSwapchainLatency=False`
  (Mali), ADPF, MP4 via AMediaCodec, `mali_crash_log.txt`.
- Zero regressão: default só muda onde o bug é provado; resto é
  kill-switch/env com default = comportamento atual.
- Não religar por padrão as 4 suspeitas da tela preta: JIT-deep,
  cache v6/v7, NEON copy, IO cache/dircache.
- Fases 4–6: o texto detalhado dessas fases **não chegou a este
  agente** (só o adendo resumido). Nada foi inventado: itens não
  visíveis ficam registrados como não executados por falta do texto;
  do que é visível (regras/filtro), só entra o provadamente seguro,
  testável local, sem regressão de default ou com kill-switch
  default=atual. O resto vira auditoria/proposta abaixo.

## FASE 1 — auditoria + baseline

Evidência 0.5.17 (logs do Eai `log.css_0_f52i.txt` e
`re7-log-20261216-223556_1_vh8n.txt`): jogo abre, save completo,
30 fps no início, cai para ~5,9–13 fps em área pesada, folhagem
branca estourada (relato visual; sem erro de textura/shader no log),
FPS duplicado (DXVK sob o HUD Android, `hud=true` + `[diag] HUD: fps`),
Launcher NPE `deliverResultsIfNeeded`/`Bundle.getString` em null no
retorno ao Launcher, cache v5 obsoleto de 277.828.116 bytes ao lado do
v8 carregado (285.079 funções, 445.494.056 bytes).

Baseline local na base `2b5834b` (árvore limpa):

- `cargo test` em `jit/` (PATH com `~/.cargo/bin`): **40 passed,
  0 failed** (+ 0 testes no binário aot_compile, 0 doc-tests).
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (207 files clean)**.
- `git diff --check`: limpo.
- **Sem SDK Android local** (`ANDROID_HOME`/`ANDROID_SDK_ROOT` vazios,
  sem `adb`): nenhum compile Android local é afirmado; prova de build
  é CI na etapa pós-revisão.

Auditoria das 4 suspeitas (defaults conferidos no código, nada religado):

- JIT-deep: `jit_deep_enabled()` só com `W64_JIT_DEEP=1`
  (`jit/src/lower.rs`); direct-link idem (`jit/src/arena.rs`).
- Cache: `CACHE_VERSION=8`, `PREV_CACHE_VERSION=5`; v6/v7 nunca
  carregam nem migram (só stale-manifest); v5 migra/AOT v5 carrega
  (`jit/src/cache.rs`).
- NEON copy / dircache / IO cache: `black_screen_suspects_defaults()`
  força `HP_NEON_COPY=0`, `HP_DIRCACHE=0`, `HP_IO_CACHE=0` sem
  sobrescrever valor explícito de `debug.re7recomp.env`
  (`android/native/android_main.c`); log `[tela-preta]` presente nos
  dois logs 0.5.17.

## FASE 2

### (1) Launcher NPE — guards data/extras null

O guard de extras já existia em `Launcher.onActivityResult` e
`Re7Activity.onActivityResult`, mas o NPE continuou nos logs 0.5.17
(retorno ao Launcher). Reforço aplicado nos dois: `data == null`
vira `new Intent()` e extras null vira `new Bundle()`, antes do
`super`. Cancelamento inalterado (Intent vazio tem `getData()==null`,
igual ao null substituído). Honestidade: o framework pode logar o NPE
antes do callback, então isto **não promete** silenciar a linha do
logcat; garante que super/SDL/leitura nunca vejam null. Sem SDK
Android local: sintaxe conferida por leitura/imports, build é CI.

### (3) Bug C — recusado

Qualquer item que exija ResizeBuffers/CreateSwapChain/resolução/
SurfaceView/buffer count está fora por regra absoluta do Eai. Não
implementado.

### (2) FPS duplicado — um contador só

Causa provada: a mesma pref `fps_hud` ligava o HUD Android do
`PadView` e `DXVK_HUD=fps` em `Re7Activity.onCreate`. Correção:
`DXVK_HUD=""` sempre (o HUD Android, alternável ao vivo no Quick
Menu, é o único contador); `HP_FPS_HUD_ANDROID` só alimenta a linha
`[diag] HUD: android|off` (override `DXVK_HUD=fps` via
`debug.re7recomp.env` continua possível p/ bisect, pois
`env_from_property()` roda depois). Com HUD desligado continua sem
contador nenhum, como antes.

### (4) dynprio/surface-pause — mudança pequena provadamente segura

Auditoria: `WILL_ENTER_BACKGROUND` pausa, restaura workers (dynprio
paused=1), desanexa surface, sincroniza caches, purge de heap;
`DID_ENTER_FOREGROUND` tentava attach e retomava. Inconsistência
provada no código: os avisos de fase `paused=0` (dynprio/precompile)
eram enviados **antes** de `attach_surface()`; com surface ainda
null o jogo ficava pausado mas os consumidores já tinham sido
avisados de "despausado", e o caminho de surface tardia
(WINDOW_RESTORED/SHOWN/EXPOSED) nunca avisava (só o feed periódico
de ~2 s corrigia). Correção mínima: os mesmos avisos movidos para
dentro de `resume_with_surface()`, depois do attach confirmado —
vale p/ os dois caminhos de resume. Nenhuma mudança em thresholds
do dynprio, nice, surface, swapchain ou resolução. Resto (ex.:
sincronizar caches fora do lifecycle, mexer em `hp_wsi_pause(1,2000)`)
fica como proposta: sem prova de ganho/segurança local, não entra.
Teste host: `tools/test_wave2.c` compila `-Wall -Wextra -Werror` e
passa (`OK wave2 logic`).

## FASE 3 — suspeitas, folhagem branca, cache v5

- **4 suspeitas**: re-auditadas na Fase 1 e **não religadas** por
  padrão (JIT-deep só `W64_JIT_DEEP=1`; cache v8 com v6/v7 nunca
  carregando; `HP_NEON_COPY/HP_DIRCACHE/HP_IO_CACHE=0` por padrão).
  Bisect continua um por vez via `debug.re7recomp.env`.
- **Folhagem branca**: nos logs 0.5.17 o conf emitido é
  `dxvk.useEarlyDiscard=True`, `d3d11.floatControls=False`,
  `samplerAnisotropy=2`, `samplerLodBias=0.50`, preset low/
  interlaced; nenhum erro de textura/shader. Nenhum dos dois é
  culpado provado e default gráfico não muda sem prova. Entra só o
  A/B: `HP_DXVK_USE_EARLY_DISCARD=0` emite `False` nos blocos Mali
  2.6.9 e 1.10.3; sem env (ou vazio/`1`) emite `True`, idêntico a
  hoje. `floatControls=False` fica incondicional (guard provado
  PanVK/Adreno em `gfx/dxvk/prepare.py`). Teste host do parse:
  default/vazio/`1`/`2` → True, `0` → False (OK). Um teste no
  celular decide: mesma cena com e sem `HP_DXVK_USE_EARLY_DISCARD=0`
  via `debug.re7recomp.env`; se a folhagem normalizar só com `0`,
  aí sim discutir default.
- **Cache v5 obsoleto (~278 MB)**: **não apagar automaticamente**.
  Não há prova de que nunca é lido: ele é fonte de migração v5→v8 e
  fallback AOT v5 (`jit/src/cache.rs`), e no log 0.5.17 aparece como
  manifest candidate do precompile e "keeping stale ... not loaded"
  só porque o v8 já existe. Apagar destruiria o fallback se o v8
  corromper/for limpo. Proposta (não implementada): botão/ação
  explícita no launcher "remover cache antigo" mostrando tamanho,
  ou limpeza opt-in após load v8 íntegro + backup — decisão do Eai,
  nunca silenciosa.

## FASES 4–6 — não executadas por falta do texto

O adendo do agente pai informou que o prompt completo inclui fases
4–6, mas o texto detalhado dessas fases não chegou a este agente.
Conforme instruído, nada foi inventado: nenhum item específico das
fases 4–6 foi implementado. O filtro que valeria (só provadamente
seguro, testável local, default sem regressão ou kill-switch
default=atual; resto auditoria/proposta) e as regras absolutas já
estão aplicados nas fases 1–3 acima. Se o texto chegar, cada item
passa pelo mesmo filtro antes de qualquer código.

## Testes finais (esta etapa)

- `cargo test` em `jit/`: **40 passed, 0 failed** (baseline e final).
- `tools/test_wave2.c` (`-Wall -Wextra -Werror -fsanitize=address,undefined`):
  `OK wave2 logic (dynprio + idle-poll)`.
- Parse `HP_DXVK_USE_EARLY_DISCARD` (harness host): default True,
  `=0` False — OK.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (208 files clean)**
  em cada commit. `git diff --check`: limpo.
- **Sem SDK Android local**: nenhum compile Android local afirmado;
  Java/C conferidos por leitura, imports e diff. Build é CI após
  revisão independente + bump único 0.5.18/59 (etapa separada).
- Versão intacta nesta etapa: `0.5.17-exp`/code 58. Nada pushado.

## Recusados / propostas (não implementados)

- Bug C e qualquer toque em ResizeBuffers/CreateSwapChain/resolução/
  SurfaceView/buffer count: recusado (regra absoluta).
- Religar as 4 suspeitas por padrão: recusado (bisect um por vez).
- Mudar default gráfico pela folhagem branca: recusado sem prova;
  só A/B `HP_DXVK_USE_EARLY_DISCARD=0`.
- Apagar cache v5 automaticamente: recusado (é fallback/migração);
  proposta de limpeza explícita/opt-in acima.
- Fases 4–6 específicas: não executadas por falta do texto.
- Qualquer promessa de FPS: nenhuma. Queda p/ 5,9–13 fps em área
  pesada continua aberta; esta etapa não a ataca com chute.

## Um teste essencial no celular (após revisão+bump+CI)

Instalar a build, confirmar a versão nova, abrir até gameplay com
HUD ligado: deve aparecer **um** contador FPS (Android), imagem do
jogo normal, e no log `[diag] HUD: android` +
`useEarlyDiscard=True` (default). Se a folhagem continuar branca,
repetir a mesma cena com `debug.re7recomp.env`
`HP_DXVK_USE_EARLY_DISCARD=0` e comparar foto/log — esse A/B decide.

## Fila 2026-12-17 (commits locais, sem push/bump; revisão depois)

Base `b0cc4cb` (já com bump 0.5.18-exp/code 59 e
`floatControls=True` no Mali, preservados). Um item por commit:

1. `ef7a20e` dynprio histerese: crédito do intervalo da amostra
   (cap 2 s) nos timers de sustain — engage <20 fps/3 s e release
   >=23 fps/2 s sem o período de feed extra; banda 20–23 e relief
   12 s/4 s intactos. `test_wave2` OK.
2. `621c727` surface lost/memshed: `WINDOW_HIDDEN/MINIMIZED` após
   o 1º present reusam a sequência única idempotente de
   pause+detach (antes, surface morta sem background seguia alvo
   de present); memshed reseta streak/episódio no pause e re-prova
   pressão com amostras frescas. Cache v5 **não** apagado (é
   fallback/migração, sem prova). `test_wave3` OK.
3. `5b6454d` auditoria 4 suspeitas (`AUDITORIA_4_SUSPEITAS_REPORT.md`):
   nenhuma religada — inocência só prova bisect no celular, um por
   vez; log `[tela-preta]` agora mostra o estado efetivo de cada
   suspeita. `test_wave13` + `test_io_cache` OK (host; NEON aarch64
   não coberto no host).
4. `c50e027` JIT CPU/boot seguro: precompile reseta fps/timers de
   fase no pause e no reset do contador de presents (sem Parked
   imediato pós-background nem amostra 0 fps fabricada).
   `cargo test` 41 passed.
5. `a78334c` screenshot no Quick Menu: PixelCopy só da SurfaceView
   (overlay/HUD fora), MediaStore `Pictures/RE7Recomp`, toast
   sucesso/falha, strings nos 5 locales (paridade 374/374).

Regras mantidas: zero toque em ResizeBuffers/swapchain/resolução/
GPL/`re7.exe`; VRAM 1800, `gplAsyncCache=False`,
`minSwapchainLatency=False`, ADPF, MP4 e `mali_crash_log.txt`
intactos; versão continua 0.5.18-exp/code 59 (sem bump novo).
Sem SDK Android local: compile Java/C é CI após revisão; nenhum
ganho de FPS prometido. Teste essencial no celular (um só, após
CI): gameplay com imagem, abrir Quick Menu, tocar Captura de tela,
confirmar toast + PNG em `Pictures/RE7Recomp` sem HUD/overlay; no
log, `[tela-preta] suspects effective:` tudo 0 e
`floatControls=True`.
