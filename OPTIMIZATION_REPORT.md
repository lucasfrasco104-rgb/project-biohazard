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

## Frente 1 (2026-12-17, pós-0.5.19) — useEarlyDiscard default Mali=False

Contexto: 0.5.19-exp/code 60 no celular — imagem normal (tela preta
resolvida), 30 fps no início caindo p/ 9–17 em área pesada, mas
folhagem/céu branco estourado **persiste** com
`d3d11.floatControls=True` confirmado no log. Logo, floatControls
sozinho não resolveu; próximo passo um-por-vez é o outro suspeito
do conf.

- **Hipótese (não provada):** o caminho de early discard do DXVK
  pode interagir mal com PanVK/TBDR nos passes de folhagem/céu.
  Nenhuma promessa de que resolve — só o teste do Eai prova.
- **Mudança (mínima, `android/native/android_main.c`):** o conf é
  gerado só ali (`gfx/dxvk/prepare.py` não tem useEarlyDiscard).
  Default sem env: Mali emite `dxvk.useEarlyDiscard = False`
  (blocos Mali 2.6.9 e 1.10.3); não-Mali continua `True`, idêntico
  a antes. Env explícito continua mandando nos dois sentidos.
- **Reverter:** `HP_DXVK_USE_EARLY_DISCARD=1` via
  `debug.re7recomp.env` volta a emitir `True` no Mali;
  `=0` força `False` em qualquer GPU.
- **Risco honesto:** perder a otimização de early discard pode
  custar tempo de GPU no Mali (FPS pode cair um pouco); nenhum
  ganho/perda de FPS é afirmado. Se o branco persistir, hipótese
  descartada e o próximo item é outro — não empilhar mudanças.
- **Teste essencial no celular (um só, após revisão+bump+CI):**
  mesma cena floresta/portão da foto do branco, tirar foto
  comparável e mandar o log; conferir
  `[dxvk] conf: ... floatControls=True useEarlyDiscard=False`.
  Branco sumiu = hipótese confirmada; persistiu = descartada.
- Testes locais: harness host do parse (`-Wall -Wextra -Werror`)
  OK — Mali sem env/vazio→False, `=1`/`=2`→True, `=0`→False;
  não-Mali inalterado em todos os casos. `git diff --check`
  limpo, `python3 tools/audit_clean_tree.py` PASS. Sem SDK
  Android local: compile C é CI após revisão. Sem push, sem bump
  (versão continua 0.5.19-exp/code 60 neste commit local).
  ResizeBuffers/swapchain/resolução/`re7.exe` intocados; VRAM
  1800, GPL off/`gplAsyncCache=False`, `minSwapchainLatency=False`,
  ADPF, MP4 e `mali_crash_log.txt` intactos; 4 suspeitas da tela
  preta continuam desligadas; cache v5 não apagado.

## Viabilidade TBDR/SPIR-V (2026-12-17, auditoria — sem mudança de código)

Pergunta: existe onde patchar shader/SPIR-V do DXVK neste repo, ou
só `dxvk.conf`/`prepare.py`? Resposta com evidência na árvore:

- **Fonte DXVK não está no repo.** `third_party` é symlink rastreado
  p/ a máquina do autor original (`/home/xhyn/...`, dangling aqui),
  está no `.gitignore`, e nenhum `.glsl/.frag/.vert/.comp/.hlsl/.spv`
  é rastreado (210 arquivos). `tools/fetch_deps.sh` clona as fontes
  pinadas no build: dxvk-native `native-1.9.2b`, dxvk-gplall
  `e9a8af02` (2.6.9), DXVK 1.10.3 `e4fd5e9e`. Sem `third_party/` nem
  `build/` locais neste clone: nenhum padrão novo de patch pode ser
  verificado contra a fonte pinada aqui.
- **Mas existe rota de patch estabelecida:** `gfx/dxvk/prepare.py`
  (2068 linhas, 1.9.2), `prepare_1103.py` (2549) e `prepare_269.py`
  (610) fazem `replace()` de strings sobre a cópia da fonte externa
  em tempo de build, com falha dura se o padrão não casar;
  `gfx/dxvk/shaders.py` compila os GLSL built-in p/ SPIR-V. Ou seja:
  patchar DXVK é viável **via prepare_*.py**, nunca em binário.
- **SPIR-V dos shaders do jogo:** nenhum prepare toca `src/dxbc/` nem
  `src/spirv/` (grep zero nos três) — a tradução DXBC→SPIR-V em
  runtime é a do DXVK pinado, intocada. Patch aí seria trabalho novo
  de tradutor, sem fonte local p/ verificar: inviável nesta sessão,
  não inventado.
- **TBDR já existe — mas não no backend de jogo.** `prepare.py` e
  `prepare_1103.py` já têm os patches TBDR (`HP_DXVK_TBDR_OPT`:
  storeOp NONE em depth read-only, `LOAD_OP_DONT_CARE` fullscreen
  opaco, subpass dependency; `HP_DXVK_RP_OPT`,
  `HP_DXVK_IMPLICIT_FLUSH`). `prepare_269.py` tem **zero**
  TBDR/renderpass/storeOp — e 2.6.9 é o backend de jogo no Mali.
  Além disso, TBDR Safe default ON (`android_main.c`:1226-1235)
  força `HP_DXVK_TBDR_OPT=0`/`RP_OPT=0`, então mesmo em
  1.9.2/1.10.3 os patches nascem desligados. Portar TBDR p/ o
  2.6.9 (era dynamic rendering, arquitetura diferente) exige a
  fonte pinada local + revisão própria: item futuro nomeado, não
  chute cego — um `replace()` sem verificar o padrão derruba o CI
  ou, pior, casa no lugar errado.
- **Chaves conf sugeridas: todas já emitidas** (`android_main.c`):
  `d3d11.relaxedBarriers=True` default com kill-switch
  `HP_DXVK_RELAXED_BARRIERS=0` e `d3d11.maxTessFactor=8` no bloco
  comum (todos os backends); `d3d11.zeroWorkgroupMemory=False` e
  `d3d11.samplerLodBias=0.50` (env `HP_DXVK_SAMPLER_LOD_BIAS`) no
  bloco Mali 2.6.9. Nada defensável p/ mudar: nenhum default novo
  sem evidência de log, e o teste da hipótese `useEarlyDiscard`
  (item anterior) ainda está pendente — mudar outro default agora
  confundiria esse teste (um por vez).
- **Conclusão:** auditoria apenas, zero mudança de código/conf.
  Próximo passo TBDR real, se o Eai quiser: sessão própria com
  `fetch_deps.sh` rodado (fonte 2.6.9 local), portar um patch TBDR
  por vez p/ `prepare_269.py` atrás de env default desligado,
  revisão do segundo agente, teste essencial no celular. Sem
  promessa de FPS/visual. Regras mantidas: ResizeBuffers/swapchain/
  resolução/`re7.exe` intocados; VRAM 1800, GPL off,
  `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF, MP4 e
  `mali_crash_log.txt` intactos; 4 suspeitas da tela preta
  desligadas; cache v5 não apagado; sem bump (0.5.19-exp/code 60).

## JIT profundo seguro (2026-12-17, um item — equivalência de flags, sem religar suspeita)

Auditoria de `jit/` (lowering, DFE/flags, direct-link), estado
0.5.19-exp/code 60 + `0db4d43` + `c195bc7`:

- **JIT-deep continua desligado por padrão**: `jit_deep_enabled()`
  (`jit/src/lower.rs:116`) só liga com `W64_JIT_DEEP=1`; direct-link
  idem (`jit/src/arena.rs:28`, ainda exige deep). Cache v8 com
  marcador `d1` p/ sessão deep (`jit/src/cache.rs:52,64`), v5 só
  migra, v6/v7 nunca carregam. Nada religado neste item.
- **DFE básica (default)**: `compute_live_flags`
  (`jit/src/lower.rs:563`) trata CALL/RET/indirect/tail como barreira
  (flags vivas na fronteira, lição da tela preta 0.5.15); produtores
  gated por padrão são ADD/SUB/CMP/TEST/AND/OR/XOR/INC/DEC/NEG/
  shifts/BT*/BSF/BSR/TZCNT/LZCNT/COMISS/UCOMISS (`lower.rs:128`).
  ADC/SBB/MUL/CLC/STC/CMC/PTEST/SHLD/SHRD/RCL/RCR só entram no
  gating sob deep; fora dele `flag_live` (`lower.rs:1613`) define a
  flag var incondicionalmente. Ressalva honesta: ZF/SF/PF/OF/AF de
  ADC/SBB passam por `set_add/sub_flags` (`lower.rs:1662,1707`), que
  lê `cur_live_flags` direto — ou seja, essas bits já são
  DFE-gated no default; só o CF de ADC/SBB é incondicional fora do
  deep. A equivalência abaixo cobre exatamente esse caminho.
- **Fusão CMP/TEST+Jcc/CMOVcc/SETcc** (`try_lower_fused_cmp_test`,
  `lower.rs:2034`): só dispara com flags mortas após o consumidor.
  P/ Jcc isso exige os **dois** sucessores matarem flags antes de
  CALL/RET — o teste antigo de branch (`mov;ret` nos dois lados)
  rodava o caminho **não-fundido** sem dizer. Cc suportados: CMP
  {2–7,12–15}, TEST {0–9,12–15}; OF/SF/PF após CMP e PF após TEST
  caem p/ `eval_cc` (`lower.rs:1751`). Estender a fusão mudaria o
  lowering default com o culpado da tela preta ainda não isolado:
  **não feito** — vira candidato só após bisect isolar o culpado.
- **Boot/`jit_init`**: pular SHA/verificação de cache sem prova de
  segurança foi recusado (regra do item); nenhuma otimização de boot
  defensável encontrada sem enfraquecer verificação.

Item implementado (só teste, zero mudança de codegen/default —
diff inteiro dentro de `mod tests` em `jit/src/lower.rs`):

- Modelo de referência independente (overflow por faixa sinalizada
  i128, carry/borrow u128, PF/AF pela definição) — não espelha as
  fórmulas do lowering, p/ um bug de fórmula não concordar consigo.
- `test_flag_equivalence_arith_adc_sbb`: ADD/ADC/SUB/SBB/CMP/AND/
  OR/XOR/TEST × larguras 1/2/4/8 × pares de valores de borda
  (0, 1, 0x0f/0x10, 0x7f/0x80, sign−1/sign/sign+1, mask−1/mask),
  ADC/SBB com carry-in 0 e 1, flags de entrada todas setadas
  (produtor que esquecer um bit é pego no flush do RET), writeback
  e preservação de bits altos conferidos; INC/DEC (CF preservado) e
  NEG nas 4 larguras; cadeia ADC/SBB 32+32 (CF exato entre metades,
  flags finais da metade alta) com 512 vetores/cadeia.
  Total: 19.236 execuções.
- `test_flag_equivalence_cc_setcc_cmov_jcc`: 16 cc × SETcc/CMOVcc/
  Jcc × produtores CMP/TEST/ADC/SBB (carry-in 0/1) × caminho fundido
  (flags mortas após consumidor; Jcc com os dois sucessores matando
  flags) e não-fundido (flags vivas até o RET). Total: 64.512
  conferências. Fusão confirmada empiricamente por instrumentação
  temporária (removida): dispara 1× por shape exatamente nos cc
  suportados acima, nunca p/ ADC/SBB com deep desligado, nunca na
  variante não-fundida. Mutação temporária em `eval_cc` (BE: OR→AND)
  fez o teste falhar — teste não é vácuo (mutação revertida).
- AF após AND/OR/XOR/TEST é indefinido na arquitetura: mascarado
  fora da comparação (não codifica comportamento indefinido).

Verificação local: `cargo test` em `jit/` **43 passed, 0 failed**
(41 antes + 2 novos; suíte ~5,8 s), `tools/audit_clean_tree.py` e
`git diff --check` limpos (ver commit). Sem promessa de FPS: ganho
deste item é rede de segurança p/ o bisect futuro — quando uma
suspeita for religada **uma por vez** (`W64_JIT_DEEP=1` já existe
como env de bisect, cache `d1` separado), esta equivalência é o
gate local que o lowering religado precisa continuar passando.
Diagnóstico extra já rodado aqui: os 2 testes também passam com
`W64_JIT_DEEP=1` no host — isso **não** prova o deep seguro no
aparelho (shapes limitados; direct-link, cache e as outras
suspeitas fora do escopo), só mostra que estes produtores/cc não
são onde o deep diverge nestes vetores. Regras mantidas: ResizeBuffers/swapchain/
resolução/SurfaceView e `re7.exe` intocados; VRAM 1800, GPL off,
`gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF, MP4 e
`mali_crash_log.txt` intactos; 4 suspeitas desligadas; cache v5
não apagado; sem bump/push neste item.

## IO/memória seguro (2026-12-17, um item — correção pontual no save memcache, sem religar suspeita)

Auditoria do existente (nada refeito):

- **io-cache** (`runtime/src/io_cache.c`): save memcache + .pak block
  LRU, geração anti-race, dedup full-set, `valid_len` parcial que
  cresce, invalidação por mutação com dev/ino capturado. Continua
  **desligado por padrão no aparelho**: `black_screen_suspects_defaults()`
  em `android/native/android_main.c:402-411` faz
  `setenv("HP_IO_CACHE","0",0)` (bisect religa um por vez via
  `debug.re7recomp.env`). Este item **não** muda default nenhum.
- **dircache** (`runtime/src/hp_wave13.h`, impl. atrás de
  `HP_W13_CACHE_IMPL`): stat/lstat + listings com TTL, geração,
  tombstones. Também desligado por padrão (`HP_DIRCACHE=0`, mesma
  função). Observação de auditoria, **não corrigida** (suspeita
  guest-visible, fora do escopo seguro): o insert de listing
  (`hp_wave13.h`, busca de slot em `hp_w13_list_snapshot`) para no
  primeiro slot inválido sem procurar um slot existente do mesmo
  diretório depois dele — pode duplicar a listing; a cópia nova fica
  em índice menor e é a servida, a sombra expira antes e a
  invalidação limpa as duas, então o efeito é só desperdício de
  slot. Candidato p/ quando o bisect liberar o dircache.
- **memshed** (`runtime/src/hp_wave3.h:186-255`): histerese
  12%/18%, 2 amostras, 1 passo/2 s, máx. 3 passos/episódio, entrada
  desconhecida (>100%) nunca sheda, reset no pause (0.5.19,
  `621c727`). Sem defeito defensável encontrado; não mexido.
- **dynprio** (`runtime/src/k32_sync.c:1504+`): histerese já
  corrigida na fila 0.5.19 (`ef7a20e`); não refeito.

Defeito encontrado e corrigido (save memcache, só afeta quem religa
`HP_IO_CACHE=1` no bisect — no default atual o código nem roda):

- O scan de evicção em `hp_savecache_fill` parava no primeiro slot
  livre (`break`), então o LRU só era calculado entre os slots
  anteriores ao buraco. Com o slot 0 invalidado (ex.: escrita de
  save) e os demais ocupados, um fill que só precisava de **uma**
  evicção p/ caber no budget era descartado como `"no slot"`
  (`fill-dropped` no log) — o save voltava a cruzar o FUSE a cada
  leitura até um fill qualquer cair por acaso. E quando havia
  vítima, era a mais velha só entre os slots antes do buraco, não
  o LRU real.
- Correção (`runtime/src/io_cache.c:233-246`): scan completo dos 4
  slots, primeiro livre + LRU verdadeiro, sem mudar budget, slots,
  geração, kill-switches (`HP_IO_CACHE`/`HP_SAVE_MEMCACHE`/
  `HP_SAVE_MEMCACHE_MB`) nem o caminho desligado.
- Teste falha-antes/passa-depois (`tools/test_io_cache.c:142`,
  modo `lru`, budget 1 MiB): A=100 KiB slot 0, B/C=400, D=100;
  invalida A; fill E=400 KiB exige evictar B (LRU). Antes:
  `fill-dropped data204.bin reason=no slot` + assert. Depois: E
  presente, B evictado, C/D intactos.

Verificação local: `tools/test_io_cache.c` compilado com
`-Wall -Wextra` e rodado em todos os modos (default, `lru`,
`paksmall`, `saveoff`, `pakoff`, `smallbudget`, `lograte`,
`HP_IO_CACHE=0`) — todos OK; `tools/test_wave13.c` e
`tools/test_wave3.c` (ASan/UBSan) — OK. Sem promessa de FPS: no
default atual (io-cache desligado) o ganho é zero; o valor é o
bisect futuro religar um cache que não perde fill à toa. Regras
mantidas: ResizeBuffers/swapchain/resolução/SurfaceView e `re7.exe`
intocados; VRAM 1800, GPL off, `gplAsyncCache=False`,
`minSwapchainLatency=False`, ADPF, MP4 e `mali_crash_log.txt`
intactos; 4 suspeitas desligadas; cache v5 não apagado; sem
bump/push neste item.

## JIT shift/rotate + precompile núcleos (2026-12-17, pós-gráfico 128bac3, sem bump/push)

### 1. JIT — um item seguro: testes de equivalência shift/rotate (sem codegen)
`test_shift_rotate_equivalence_by_cl` (`jit/src/lower.rs`, commit
`fe671c4`): SHL/SHR/SAR/ROL/ROR por CL, larguras 1/2/4/8, contra
referência iterativa bit a bit (não espelha as fórmulas do
lowering), valores de borda, CL bruto acima da máscara (32/33/63/
64/255 → máscara 31 p/ w<8, 63 p/ w=8) e contagem mascarada 0
preservando **todas** as flags (entry all-set e all-clear).
Assertado: resultado (com preservação de bits altos em 8/16 e
zero-extend em 32), ZF/SF/PF do resultado e CF (último bit
deslocado) p/ SHL/SHR/SAR com 1 ≤ count ≤ bits, preservação de
ZF/SF/PF em ROL/ROR. Suíte: 43 → 44 testes, todos OK.
jit-deep/direct-link seguem desligados; nenhum default mudou.

**Gaps encontrados e provados por execução (probe temporário,
removido; NÃO corrigidos — correção muda codegen e exige decisão
de versão de cache, pois o cache v8 atual guarda código com o
comportamento antigo):**
- OF nunca é definido pelo lowering de shift/rotate
  (`lower.rs` ramo Shl..Ror só define ZF/SF/PF/CF; ROL/ROR não
  define flag nenhuma). Arquiteturalmente OF é definido p/ shift/
  rotate de 1 bit: `shl eax,1` com a=0x40000000 deveria dar OF=1,
  deu OF=0 (stale); `rol eax,1` com a=0x80000000 deveria dar CF=1,
  deu CF=0 (stale).
- SAR com count > bits: CF sai 0 em vez do bit de sinal
  (`sar al,20`, a=0x80 → resultado 0xff correto, CF=0, deveria 1).
- Extra, fora do item: POPCNT define SF/PF a partir da **fonte**
  (`set_logic_flags(v, w)`), quando o arquitetural é SF=PF=CF=OF=AF=0
  e ZF=(fonte==0): `popcnt eax,ebx` com ebx=0x80000000 deu
  resultado 1 correto mas SF=1/PF=1. Mesmo tratamento: candidato a
  um pacote único de correção de flags + bump de `CACHE_VERSION`
  (v8→v9, recompilação completa no aparelho) decidido pelo dono/
  revisor, não embutido silenciosamente num item "seguro".

### 2. Precompile — auditoria de núcleos + partição gated (commit `460e522`)
Estado auditado (sem defeito que justificasse mudar default):
base fixa de 2 workers little nice+10 (`W64_JIT_PRECOMPILE=N`
clamp 1–4 existe mas o Launcher sempre manda "1"), boost só no
wait explícito até total 6 e ≤ núcleos−1, todos os núcleos
nice+5, duty por fase + backpressure já limitam competição com
gameplay. Mudar contagem default seria chute sem medição no
aparelho — não feito.
- **Partição de afinidade opt-in** `HP_PRECOMPILE_PIN_PARTITION=1`
  (default off = pin compartilhado atual, idêntico): base divide
  o cluster little em subconjuntos disjuntos round-robin (G99:
  6 little/2 workers → {0,2,4}+{1,3,5}, cada um com ≥2 núcleos p/
  fugir de thread do jogo com prioridade maior) e boost divide
  todos os núcleos ({0,4},{1,5},{2,6},{3,7} em 8/4). Menos núcleos
  que workers, 1 worker ou índice fora → pin compartilhado.
  Log mostra `little-part([...])`/`all-part([...])` quando ativo.
  Hipótese (não provada, sem promessa): menos migração/contenção
  entre os dois compiladores; medir pelo `queue entries/s` do log
  `[jit-pre]` com/sem a env num sweep wait.
- **`cpu_capacity` cacheado** (`OnceLock`): spawner +
  `online_cores()` + até 6 workers rescaneavam até 64 arquivos
  sysfs cada; capacity é estático por boot, agora 1 scan total.
  Único efeito no default, sem mudança de comportamento.
- Teste novo `pin_partition_opt_in_and_disjoint_subsets` (default
  off, disjunção/cobertura, fallbacks). Suíte final: **45/45 OK**,
  `audit_clean_tree.py` PASS, warnings pré-existentes inalterados.

Regras mantidas: ResizeBuffers/swapchain/GPL intocados, sem
religar jit-deep/direct-link, sem bump, sem push — commits locais
`fe671c4` (JIT testes), `460e522` (precompile) + este relatório.
