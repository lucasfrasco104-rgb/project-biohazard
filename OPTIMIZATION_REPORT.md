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

## GPU Mali — rodada 2026-12-17 (programador; revisão independente depois; sem bump/push)

Base local: `cfbe6cc` = 0.5.21-exp/code 62 (a que o Eai confirmou
corrigir 100% o branco da folhagem/céu). Pedido tratado como proposta
a verificar, "só os que vale", um por vez: pres=58–62% do frame,
~20,8 FPS em área externa, Mali-G57 MC2 + PanVK. Escopo só GPU —
nenhum item CPU/IO nesta rodada. Item 3 do prompt (swapchain 8→3 +
travar 960x432) **não implementado**: proibido pela regra do próprio
Eai (nunca mexer swapchain/resolução), sem exceção nesta rodada.

### Feito (único item): `d3d11.samplerAnisotropy` 2 → 1 no perfil Mali 2.6.9

- Onde era emitido: só no bloco `mali_269_no_gpl` de
  `android/native/android_main.c` (antes: linha 1577, hardcoded `= 2`,
  sem kill-switch/env; log fixo `samplerAnisotropy=2`). Entrou sem
  teste isolado na integração `2959256` (0.5.15) e foi mantido.
- Não é no-op comprovado: os presets do seed pedem `Anisotropic2`
  (low, `android_main.c:1088`), `Anisotropic8` (balanced, `:1077`) e
  `Anisotropic16` (high, `:1091`); um cap de 1 fica abaixo do pedido
  de todos os presets para os samplers que o jogo cria como
  anisotrópicos (sampler não-anisotrópico não é afetado). Config
  preservada com 8/16 já era capada em 2; agora capa em 1.
- Diff (só `android/native/android_main.c`, bloco Mali 2.6.9):
  default `sampler_aniso = 1`, emitido como
  `d3d11.samplerAnisotropy = %d`, e kill-switch novo
  `HP_DXVK_SAMPLER_ANISO` seguindo o padrão do
  `HP_DXVK_SAMPLER_LOD_BIAS` logo acima (parse + clamp): `2` restaura
  o cap anterior p/ A/B sem rebuild, `-1` = escolha do jogo, `0` =
  AF off, clamp `-1..16`, valor inválido mantém o default 1.
  Log passa a imprimir o valor real (`samplerAnisotropy=%d`).
- **Honestidade: ganho de FPS NÃO provado.** Hipótese: menos AF =
  menos bandwidth de textura no MC2 em área externa. Custo possível
  é visual (blur/shimmer em ângulo rasante), não é a classe do
  branco da folhagem — `samplerLodBias` continua `0.00` e
  `dxvk.useEarlyDiscard=False` no perfil Mali, intocados (conferido
  no diff final). Teste no celular do Eai decide; se piorar visual
  sem ganho, `HP_DXVK_SAMPLER_ANISO=2` volta ao anterior sem rebuild.
- Linha de log p/ conferir no aparelho (default, sem env):
  `[dxvk] Mali 2.6.9: useEarlyDiscard=False zeroWorkgroupMemory=False forceSampleRateShading=False disableMsaa=True maxFeatureLevel=11_0 samplerAnisotropy=1 samplerLodBias=0.00`

### Não feito nesta rodada (auditoria com evidência, decisão futura um por vez)

1. **RelaxedPrecision/FP16 no emissor SPIR-V do DXVK 2.6.9 — não
   implementado.** A fonte do DXVK não está no repo: é buscada no
   build por `tools/fetch_deps.sh:38-42` (dxvk-gplall pinado em
   `e9a8af02...`) e patchada por `gfx/dxvk/prepare_269.py`, cujo
   mecanismo é só `replace(rel, old, new)` textual
   (`prepare_269.py:22`, primeira ocorrência) sobre a fonte externa.
   `prepare_269.py` tem **zero** ocorrências de
   SPIR-V/DXBC/RelaxedPrecision (grep = 0): nenhum patch toca
   `src/dxbc/` nem o emissor; os patches existentes são
   loader/log/WSI/presenter/memória/device/pipeline-cache
   (`prepare_269.py:75-586`). Portar um pass RelaxedPrecision exige
   sessão própria: escolher o ponto exato no emissor da fonte pinada
   (sem a fonte no repo, o padrão textual nem pode ser validado
   localmente), decidir escopo (fragment only? quais ops — Relaxed
   em tudo pode quebrar precisão de posição/depth/pós), invalidar
   cache de pipeline/shader, e testar visual no aparelho (classe de
   risco parecida com a do branco: precisão menor em lighting/bloom).
   Um patch por vez, com kill-switch, nunca junto com outro item.
2a. **Downscale de shadow maps/volumetric/SSR interceptando D3D11 —
   não implementado.** Não existe wrapper D3D11 próprio semântico:
   `gfx/hp_d3d11.cpp:3-6` — "No wrapper objects: the guest is
   identity-mapped and receives DXVK's own interface pointers"; o
   jogo fala direto com o DXVK via forwarding
   (`runtime/src/native_call.c:352,537`). O único gancho de
   `CreateTexture2D` é diagnóstico e gated: só é classificado com
   `HP_TEXLOG`/`HP_RESLOG` (`gfx/hp_d3d11.cpp:560-565`) e o handler
   (`:438-458`) só loga/contabiliza e chama o original com o `desc`
   const intacto. Não há como identificar semanticamente "isto é
   shadow map / volumetric / SSR" a partir do desc (largura/altura/
   formato/bind flags, sem nome nem contexto de pass); heurística
   por tamanho/formato pegaria RTs errados, e encolher a textura sem
   encolher views/viewport/copies que o jogo assume dessincroniza o
   render (classe tela-preta/corrupção). Exigiria camada nova sempre
   ligada + heurísticas validadas por log de textura do aparelho —
   sessão própria, um alvo por vez, começando por log, não por corte.
2b. **Mip-bias +0.25 só em difusas/albedo — não implementado.** Não
   há gancho de sampler: `CreateSamplerState` não aparece em
   `gfx/hp_d3d11.cpp` (grep = 0; nenhum slot NK_ de sampler em
   `hp_native_classify`, `:525-...`). E mesmo com gancho, sampler não
   carrega a textura: o mesmo sampler state é reusado entre
   materiais/passes, então "só difusa/albedo" não é distinguível na
   criação do sampler — exigiria interceptação dentro do DXVK
   (binding SRV+sampler por draw) ou heurística frágil. Risco da
   mesma classe do branco: `samplerLodBias` global +0.5 causou o
   branco da folhagem (revertido, confirmado no celular na 0.5.21);
   bias seletivo mal mirado reintroduz o risco sem o benefício
   provado. Não vale nesta rodada; se um dia, dentro do DXVK, um
   patch por vez, com kill-switch e teste visual na mesma cena.

### Testes locais desta rodada

- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (210 files clean)**.
- `git diff --check`: limpo.
- Harness de geração de `dxvk.conf`: **não existe** no repo
  (nenhum teste cobre esse bloco). No lugar, teste local em `/tmp`
  compilando as linhas reais extraídas do parser novo
  (`android_main.c:1592-1602`, `gcc -Wall -Wextra -Werror`):
  unset→1, `""`→1, `1`→1, `2`→2, `0`→0, `-1`→-1, `16`→16,
  `99`→16 (clamp), `-5`→-1 (clamp), `abc`→1 (inválido mantém
  default) — 10/10 OK.
- `cargo test` do JIT: não rodado — JIT intocado nesta rodada.
- **Sem SDK Android local** (`ANDROID_HOME`/`ANDROID_SDK_ROOT`
  vazios, sem `adb`): nenhum build Android completo local é
  afirmado; prova de build é CI, só quando o Eai mandar subir.

### Regras conferidas no diff final

`samplerLodBias=0.00` (default 0.0) e `dxvk.useEarlyDiscard=False`
no perfil Mali intocados; ResizeBuffers/swapchain/resolução/
SurfaceView/`re7.exe` intocados; GPL off
(`enableGraphicsPipelineLibrary=False`, `gplAsyncCache=False`),
VRAM 1800, `minSwapchainLatency=False`, ADPF/MP4/
`mali_crash_log.txt` intactos; 4 suspeitas da tela preta seguem
desligadas (JIT-deep/direct-link, cache v6/v7, NEON copy, IO
cache/dircache), cache v5 preservado. Sem bump de versão, sem push,
sem build CI — commit local único desta rodada GPU.

## CPU/IO (2026-12-17, um item — kill-switch + telemetria do memcache de save real, sem religar suspeita)

Auditoria (k32_file.c ReadFile/pak, io_cache.c, steam.c memcache,
prefetch.c, dynprio em k32_sync.c, memshed em android_main.c/hp_wave3.h,
precompile gated): prefetch/dynprio/memshed já têm kill-switch
(`HP_PREFETCH=0`, `HP_DYNPRIO=0`, `HP_MEMSHED=0`) e telemetria própria;
pak LRU/dircache seguem OFF por default (`HP_IO_CACHE=0`/`HP_DIRCACHE=0`
forçados em `android_main.c` black_screen_suspects_defaults) e nada foi
religado. Picos de leitura síncrona (172 ms com `HP_IO_CACHE=0`),
MemAvailable 8% com memshed liberando 0 e pres 58–62% do frame
(~20,8 fps externo, GPU-bound provável) seguem sem causa CPU/IO nova
provada — nenhum ganho de FPS é afirmado nesta rodada.

Defeito defensável encontrado e corrigido (`runtime/src/steam.c`): o
memcache de save que realmente serve o guest (`rs_cache_read`, 4 slots,
≤16 MiB/arquivo) **não era gateado por `HP_IO_CACHE`** — esse switch só
controla o `io_cache.c`, cuja API `hp_savecache_*` não tem caller. Ou
seja: `[io-cache] save_memcache=off` no log nunca significou leitura de
save sem cache, o summary do io_cache reportava um cache morto, e esse
era o único cache de buffer do guest ligado por default sem kill-switch
nem contadores — impossível de bisectar. Correção mínima e reversível,
default inalterado (continua ON, comportamento anterior exato):
`HP_STEAM_RSCACHE=0` faz bypass (slice read ranged, nada cacheado,
`*hit=2`, log `(memcache off)`), contadores hits/fills/bypass_off/
invalidations/bytes_saved sob o mutex existente e summary no
`SteamAPI_Shutdown`. Nenhuma das 4 suspeitas foi religada; o default
deste cache não mudou (não é uma suspeita nova, é o estado atual
tornado desligável e mensurável).

### Linhas de log para conferir no aparelho

- `[steam] rs_memcache=on slots=4 max=16 MiB (HP_STEAM_RSCACHE=0 off; HP_IO_CACHE does not gate this cache)` — 1x, na primeira leitura de save.
- `[steam] RemoteStorage FileRead(...) -> N (memcache hit|fill|off)`.
- `[steam] rs_memcache summary why=steam-shutdown enabled=1 hits=... fills=... bypass_off=... invalidations=... bytes_saved=... entries=... cached=... B`.
- Bisect (um por vez, via `debug.re7recomp.env`): `HP_STEAM_RSCACHE=0`
  deve mostrar `rs_memcache=off`, `(memcache off)` e `bypass_off>0`,
  `hits=0` no summary. Ganho/perda de FPS: **não provado** — só o
  teste no celular decide; a hipótese é só "agora dá pra medir/isolar".

### Testes locais desta rodada

- Harness `/tmp` extraindo o bloco real `rs_cache_*` do `steam.c`
  (gcc `-Wall -Wextra -Werror`): reescrita same-size com mtime
  restaurado — **antes** do fix, `HP_STEAM_RSCACHE=0` servia bytes
  velhos do cache (FAIL, exit 2); **depois**: default/`=1` hit com
  bytes cacheados + invalidação força bytes novos (ALL OK on),
  `=0` bypass com bytes frescos e `hits=0 fills=0 bypass_off=2` no
  summary (ALL OK off).
- `gcc -fsyntax-only -Iruntime/src -Iruntime/include runtime/src/steam.c`: OK (1 warning pré-existente em cpu64.h, fora do diff).
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver commit.
- **Sem SDK Android local**: nenhum build Android é afirmado; prova de
  build é CI, só quando o Eai mandar subir. Sem bump, sem push.

### Regras conferidas no diff final

Diff só `runtime/src/steam.c` + esta seção. GPU intocada
(anisotropia 1, `samplerLodBias=0.00`, `useEarlyDiscard=False`),
ResizeBuffers/swapchain/resolução/SurfaceView/`re7.exe` intocados,
codegen JIT intocado, GPL off, VRAM 1800, `minSwapchainLatency=False`,
ADPF/MP4/`mali_crash_log.txt` intactos, 4 suspeitas desligadas por
default (JIT-deep/direct-link, cache v6/v7, NEON copy, IO
cache/dircache), cache v5 preservado.

## Áudio/Input (2026-12-17, um item — SubmitSourceBuffer com fila cheia retorna o erro real, sem mudar latência/buffer)

Auditoria (`runtime/src/xaudio2.c`, `wasapi.c`, `xinput.c` +
`hp_wave7.h`, input do `user32.c`): XInput sem defeito defensável
novo — cache por (present, geração) com re-leitura da geração após o
hit (`xinput.c:95-98`), latch de toque expira por present
(`xinput.c:36-44`), pad sempre conectado no Android. WASAPI/user32
sem item que valha nesta rodada (candidatos nomeados abaixo, um por
vez). Defaults de latência/buffer intactos: `HP_AUDIO_Q_MULT`
default 4, período N=256, `target_q`/`LOW_Q` e cadência de callbacks
não mudaram; nenhuma suspeita da tela preta religada; decoder
FMV/MP4 não tocado.

Defeito defensável encontrado e corrigido (`runtime/src/xaudio2.c`):
`SubmitSourceBuffer` com a fila da voz cheia (`XA_MAX_BUFS`=64 =
`XAUDIO2_MAX_QUEUED_BUFFERS`) **descartava o buffer e retornava
S_OK** — o contexto do guest nunca voltava via `OnBufferEnd`
(buffer do Wwise vazado, voz pode travar esperando) e só os 8
primeiros descartes logavam, depois silêncio para sempre. No
Windows esse submit retorna `XAUDIO2_E_INVALID_CALL`
(`0x88960001`) e o guest mantém a posse do buffer. Correção mínima
e reversível: overflow contado em `g_submit_overflow` (sob o
`g_xamu` existente), retorno `0x88960001`, contador `submit_ovf`
(cumulativo) na linha de 10 s do mixer. Kill-switch
`HP_AUDIO_SUBMIT_ERR=0` restaura drop-e-S_OK exato (contador segue
contando, A/B mensurável). Se `submit_ovf` ficar 0 no aparelho,
comportamento é idêntico ao anterior — nenhum ganho de FPS/latência
é afirmado; o ganho possível é só não vazar contexto se a fila
encher durante um hitch.

Candidatos auditados e **não** implementados (um por vez, próximo
teste mínimo entre parênteses): arrays de callback do mixer com
teto 64 (`xaudio2.c:245-246`, `npass < 64`, `ndone < 64`) contra
128 vozes — voz de callback além da 64ª nunca recebe
`OnVoiceProcessingPassStart` e `OnBufferEnd` excedente é descartado
em silêncio (conferir no log quantas vozes com callback o RE7 usa;
Wwise tende a 1 sink); `underruns`/`qlow` contam polls do loop
(`xaudio2.c:254,341`), não episódios — número não comparável entre
builds/cadências (adicionar episódios edge-triggered ao lado);
pump WASAPI com deadline absoluto sem resync (`wasapi.c:535,552,620`)
— após stall longo, iterações de catch-up em rajada/spin até o
deadline alcançar o relógio; `LoopCount` >255 inválido vira loop
infinito (`xaudio2.c:396,430`, só decrementa se `< 255`) em vez de
`XAUDIO2_E_INVALID_CALL`.

### Linhas de log para conferir no aparelho

- `[xaudio2] last 10.0s: ... exhausted N submit_ovf N bp_ep ...` —
  `submit_ovf 0` = caminho nunca disparou, nada mudou na prática.
- Se disparar (máx. 8 linhas): `[xaudio2] SubmitSourceBuffer overflow (qn=64) -> 0x88960001 submit_ovf N`.
- Bisect (um por vez, via `debug.re7recomp.env`):
  `HP_AUDIO_SUBMIT_ERR=0` deve mostrar `-> 0x0` nessas linhas e o
  mesmo `submit_ovf` crescendo. FPS/latência: **não provado** — só
  o teste no celular decide, e só importa se `submit_ovf > 0`.

### Testes locais desta rodada

- Harness `/tmp` incluindo o `xaudio2.c` real (stubs só dos
  externs): voz com `qn=63` → 64º submit S_OK e `qn=64`; 65º submit
  **antes** do fix retornava `rax=0` (FAIL, exit 2); **depois**:
  default/`=1` → `rax=0x88960001`, `qn` inalterado (ALL OK on);
  `HP_AUDIO_SUBMIT_ERR=0` → `rax=0`, `qn` inalterado (ALL OK off).
  O harness também pegou sign-extension do HRESULT na primeira
  versão do fix (`0xffffffff88960001`), corrigido com `uint32_t rc`.
- `gcc -fsyntax-only -Iruntime/src -Iruntime/include runtime/src/xaudio2.c`: OK.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver commit.
- **Sem SDK Android local**: nenhum build Android é afirmado; prova
  de build é CI, só quando o Eai mandar subir. Sem bump, sem push.

### Regras conferidas no diff final

Diff só `runtime/src/xaudio2.c` + esta seção. GPU/CPU-IO anteriores
intactos (anisotropia 1, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, `HP_STEAM_RSCACHE`), ResizeBuffers/
swapchain/resolução/SurfaceView/`re7.exe` intocados, codegen JIT
intocado, GPL off, VRAM 1800, `minSwapchainLatency=False`,
ADPF/MP4/`mali_crash_log.txt` intactos, 4 suspeitas desligadas por
default (JIT-deep/direct-link, cache v6/v7, NEON copy, IO
cache/dircache), cache v5 preservado.

## Shaders (2026-12-17, um item — `invariantPosition=False` no Mali 2.6.9, sem religar suspeita)

Base local: `3651261` (áudio) sobre `358c136` (CPU/IO) e `198613a`
(GPU aniso 1), base `0.5.21-exp/code 62`. Branco corrigido no
celular: `samplerLodBias=0.00` e `useEarlyDiscard=False` são defaults
vencedores travados — não tocados nesta rodada (conferido no diff).
Prompt Gemini tratado como proposta; RelaxedPrecision/FP16 e
sanitização NaN/Inf **não** implementados às cegas (plano concreto
abaixo).

### Auditoria (evidência arquivo:linha)

- Fonte DXVK fora do repo: `tools/fetch_deps.sh` pina dxvk-gplall em
  `e9a8af02...`; `gfx/dxvk/prepare_269.py` (610 linhas) só faz
  `replace()` textual (primeira ocorrência, `:22-41`), cópia,
  `version.h` e glslang dos built-ins (`:53-72`, Vulkan 1.3, **sem**
  `spirv-val` — diferente de `gfx/dxvk/shaders.py:11-14`, que valida
  os built-ins 1.9.2/1.10.3 em Vulkan 1.1 e nem roda p/ o 269:
  `tools/build.sh:99-110`). Zero SPIR-V/DXBC/RelaxedPrecision no
  prepare_269; nenhum patch toca o emissor DXBC→SPIR-V.
  `gfx/hp_d3d11.cpp` é identity-mapped, sem `CreateSamplerState`
  próprio — não há onde injetar mip-bias por textura (e nem deve:
  reintroduziria a classe do branco).
- `dxvk.conf` gerado em `android/native/android_main.c`: comum
  `disableMsaa=True`, `maxFeatureLevel=11_0`, `maxTessFactor=8`,
  `relaxedBarriers` (kill-switch `HP_DXVK_RELAXED_BARRIERS=0`),
  `floatControls` (Mali=True, kill-switch `HP_DXVK_FLOAT_CONTROLS=0`);
  Mali 2.6.9: GPL off (`enableGraphicsPipelineLibrary=False`,
  `gplAsyncCache=False`), `enableAsync`, `numCompilerThreads=2`,
  `framePace="low-latency"`, `minSwapchainLatency=False`,
  `useEarlyDiscard=False`, `zeroWorkgroupMemory=False`,
  `forceSampleRateShading=False`, `samplerAnisotropy=1`
  (`HP_DXVK_SAMPLER_ANISO`), `samplerLodBias=0.00`
  (`HP_DXVK_SAMPLER_LOD_BIAS`), VRAM `dxgi.maxDeviceMemory=1800`.
  Cache: `DXVK_STATE_CACHE_PATH=dxvk269_cache` + VkPipelineCache
  persistente patchado no prepare_269 (`vk_pipeline.cache`, load/save
  com log de razão/errno) + `MESA_SHADER_CACHE_DIR` — persistência de
  shader/pipeline já existe nos três níveis; nada a corrigir aqui.
- **Lacuna achada:** `d3d11.invariantPosition` não era emitido no
  2.6.9 e o `prepare_269.py` não tem o patch que os outros backends
  têm — `prepare.py:1309-1315` e `prepare_1103.py:1776-1782` viram o
  default `true→false` sob `__ANDROID__` em `d3d11_options.cpp` e
  leem `HP_DXVK_NO_INVPOS`. Ou seja: 1.9.2 e 1.10.3 rodam sem posição
  invariante no Android; o backend de jogo (2.6.9) rodava **com**.
- Existência da chave no 2.6.9 verificada antes de emitir (chave
  inexistente = não emite, lição `enableSampleShading`/`maxChunkSize`):
  o guia `dxvk.conf` do próprio fork dxvk-gplall documenta
  `d3d11.invariantPosition` com default `True`, recomendado `False`,
  "per-game performance tweak" (declarar posição de vértice invariante
  resolve Z-fighting a um pequeno custo de performance). Default
  `true` também é o padrão textual que prepare.py/prepare_1103.py
  patcham nas fontes 1.9.2/1.10.3.

### Feito (único item): emitir `d3d11.invariantPosition = False` no bloco Mali 2.6.9

- Só `android/native/android_main.c`, bloco `mali_269_no_gpl`, junto
  das chaves sampler: nova linha no `dxvk.conf` + valor real na linha
  de log `[dxvk] Mali 2.6.9: ... invariantPosition=%s`.
- Kill-switch reaproveita o env da casa com semântica idêntica à dos
  backends patchados: `HP_DXVK_NO_INVPOS=0` restaura `True` (A/B sem
  rebuild); qualquer outro valor setado (incl. vazio) mantém `False`;
  unset = `False` (novo default Mali, alinhado aos outros backends).
- **Honestidade: ganho de FPS NÃO provado.** Hipótese: a decoração
  `Invariant` na posição pode custar no caminho de vértice do
  PanVK/Mali-G57; só o teste no celular decide. Custo possível é
  visual: Z-fighting ou mismatch de posição entre passes (shadow ×
  main) se o RE7 depender disso — conferir parede/chão/decal em
  movimento na mesma cena do teste do aniso. Não é a classe do
  branco da folhagem (sem relação com mip-bias/early-discard).
- Efeito colateral esperado: o SPIR-V emitido muda, então o primeiro
  boot após o flip pode recompilar pipelines (miss de
  pipeline/state cache, não corrupção) — não julgar FPS/stutter pelo
  primeiro boot frio.

### Candidatos auditados e não implementados (um por vez)

1. **RelaxedPrecision/FP16** — plano abaixo, sessão própria.
2. **`spirv-val` nos built-ins do prepare_269** (`prepare_269.py:53-72`
   compila sem validar; `shaders.py` valida os outros backends e roda
   no mesmo passo 3/7 do `tools/build.sh`, logo a ferramenta existe no
   CI): correção de build segura e reversível, mas ganho runtime zero
   — candidato a próxima rodada de higiene, não misturar com item de
   performance.
3. **`d3d11.relaxedGraphicsBarriers` / `cachedDynamicResources`** —
   aparecem no guia do fork, mas sem prova de existência/semântica no
   pin `e9a8af02` (2.6.9) e a classe barreira já tem
   `relaxedBarriers=True` ativo; empilhar relaxamento de barreira sem
   isolar é a classe de corrupção visual — recusado nesta rodada.
4. **`dxvk.useRawSsbo`** — só evidenciado nos prepares antigos
   (default `Auto`, env `HP_DXVK_RAW_SSBO`); forçar no Mali sem prova
   de suporte/semântica no pin é chute — recusado.
5. **Sanitização NaN/Inf** — `floatControls=True` no Mali já é o
   controle existente (branco resolvido com ele + lodBias 0 +
   earlyDiscard False); sanitizar no emissor exigiria o mesmo patch
   externo do item 1, sem sintoma atual que o justifique.

### Plano concreto RelaxedPrecision (sessão própria, nada implementado)

1. Baixar a fonte pinada (`tools/fetch_deps.sh`, dxvk-gplall
   `e9a8af02...`) fora do repo e confirmar na fonte: onde
   `invariantPosition`/`floatControls` são lidos
   (`src/d3d11/d3d11_options.cpp` esperado), se já existe uso de
   `RelaxedPrecision` no emissor (`grep -rn RelaxedPrecision src/dxbc
   src/spirv src/d3d11`) e qual é a API de decoração
   (`src/spirv/spirv_module.*` esperado; os diretórios `src/dxbc/` e
   `src/spirv/` existem no pin — `gfx/dxvk/CMakeLists_269.txt:22`).
   Nome de arquivo só vira alvo depois dessa confirmação.
2. Escopo mínimo: só fragment shader, só ops aritméticas de cor
   (add/mul/mad/dot), fora posição/depth/derivadas/coordenada de
   textura e fora compute. Kill-switch por env lido no patch de
   options (padrão `HP_DXVK_*`), default **off** na primeira build de
   teste; ligar é o experimento, não o default.
3. Patch via `prepare_269.py` `replace()` com `expected_count` e
   padrão textual validado contra a fonte pinada localmente (rodar o
   prepare numa cópia e compilar o arquivo tocado, nem que seja
   syntax-only com headers do pin).
4. Validação SPIR-V: capturar um shader real (DXVK state cache /
   dump), gerar SPIR-V com/sem, `spirv-val --target-env vulkan1.3` +
   `spirv-dis` diff mostrando só decorações `RelaxedPrecision`
   adicionadas nos ids pretendidos; nenhum outro diff.
5. Cache: a opção tem de entrar na chave do state cache ou o teste
   A/B lê pipeline velho — verificar na fonte como `floatControls`
   participa da chave e seguir o mesmo caminho; se não participar,
   bump de diretório de cache no experimento.
6. A/B no aparelho, mesma cena (exterior da mansão, onde pres=58–62%):
   env off/on, conferir branco/bloom/folhagem (classe de risco de
   precisão em lighting) antes de qualquer número de FPS; um item por
   vez, nunca junto com outro flip.

### Linhas de log para conferir no aparelho

- Default (sem env):
  `[dxvk] Mali 2.6.9: useEarlyDiscard=False zeroWorkgroupMemory=False forceSampleRateShading=False disableMsaa=True maxFeatureLevel=11_0 samplerAnisotropy=1 samplerLodBias=0.00 invariantPosition=False`
- Bisect/A/B: `HP_DXVK_NO_INVPOS=0` (via `debug.re7recomp.env`) deve
  mostrar `invariantPosition=True` na mesma linha e
  `d3d11.invariantPosition = True` no `dxvk.conf` gerado; resto
  idêntico (`samplerLodBias=0.00`, `useEarlyDiscard=False` travados).
- Primeiro boot pode mostrar recompilação de pipeline
  (`DXVK-269: VkPipelineCache loaded ...` com cache menor/miss) —
  esperado pelo SPIR-V novo, não é regressão.

### Testes locais desta rodada

- Harness host `/tmp` do parse + emissão (`-Wall -Wextra -Werror`):
  unset→`False`, `HP_DXVK_NO_INVPOS=0`→`True`, `=1`/vazio/`00`→`False`,
  linhas `d3d11.invariantPosition = False/True` exatas — ALL OK.
- Conferência de formato do `fprintf` editado: 4 conversões
  (`%s %d %.2f %s`) × 4 argumentos na ordem — OK.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver commit.
- **Sem SDK Android local**: nenhum build Android é afirmado
  (`android_main.c` inclui SDL3/android/jni, sem syntax-only honesto
  aqui); prova de build é CI, só quando o Eai mandar subir. Sem bump,
  sem push.

### Regras conferidas no diff final

Diff só `android/native/android_main.c` + esta seção. Rodadas
anteriores intactas (anisotropia 1, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, `HP_STEAM_RSCACHE`, áudio
`submit_ovf`), ResizeBuffers/swapchain/resolução/SurfaceView/
`re7.exe` intocados, codegen JIT intocado, GPL off
(`enableGraphicsPipelineLibrary=False`/`gplAsyncCache=False`), VRAM
1800, `minSwapchainLatency=False`, ADPF/MP4/`mali_crash_log.txt`
intactos, 4 suspeitas desligadas por default (JIT-deep/direct-link,
cache v6/v7, NEON copy, IO cache/dircache), cache v5 preservado.

## Android (2026-12-17, um item — domínio único do FPS cap {30,40,48,60})

### Auditoria (evidência arquivo:linha, antes do diff)

- **Defeito escolhido: `fps_cap` tinha três domínios divergentes.**
  Launcher/native conheciam {30,48,60} (`Launcher.java:101`
  comentário, ciclo `60->48->30`, label sem 40;
  `android_main.c` parse de `W64_FPS_CAP` só aceitava
  30/48/60, resto virava 60), enquanto o Quick Menu conhecia
  {30,40,60} e coagia o resto (`PadView.java` construtor:
  48 gravado — ex.: perfil Balanced, `Launcher.java:845` —
  virava **60 na tela** com o pacer rodando 48; um toque na
  linha então gravava 30). No sentido inverso, um 40 do Quick
  Menu era exibido como 60 no Launcher e parseado como 60 no
  seed/diag nativo, com o pacer (`gfx/hp_d3d11.cpp`
  `effective_fps_cap`, aceita qualquer valor) rodando 40.
  Fresh install idem: `PadView` lia a pref com default 30
  enquanto o launch usava `defaultFps()` do Launcher.
- **Preset x melhorias novas**: `samplerAnisotropy=1` e
  `invariantPosition=False` são emissão nativa do bloco Mali
  2.6.9 (`android_main.c:1635-1642`), não chave de preset —
  nenhum preset precisa (nem deve) incluí-los; GPL já é
  forçado off no Mali mesmo com `dxvk_async=gpl_async` do
  preset Mali (`android_main.c` `mali_269_no_gpl`). Nada a
  fazer aí sem inventar chave.
- **Screenshot** (`Re7Activity.captureScreenshot`): guardas de
  surface/bitmap/PixelCopy/MediaStore presentes, `IS_PENDING`
  limpo, uri deletada em erro, `screenshotInFlight` resetado
  em todos os caminhos; minSdk 29 cobre
  `RELATIVE_PATH`/`IS_PENDING`. Sem defeito defensável —
  confirmação no celular segue pendente (0.5.19).
- **Listeners/vazamento**: thermal + back callback removidos
  no `onDestroy` do `Re7Activity`; vídeo/áudio/back removidos
  no `onDestroy` do Launcher, `autoBackupTick` no `onPause`.
  Sem vazamento defensável nesta rodada.
- **NPE framework no tail**: já normalizado em
  `onActivityResult` (Launcher/Re7Activity); o log pode vir
  antes do callback, como documentado no código — nada novo
  defensável sem log novo.

### Feito (único item)

- Novo `FpsCap.java` (puro, sem Android): domínio
  {30,40,48,60}, `normalize` (nearest, empate p/ baixo,
  clamp nas pontas), `next` ascendente (Quick Menu),
  `prev` descendente (direção histórica do Launcher).
  Os dois passos intermediários são mantidos — 40 do Quick
  Menu e 48 do Launcher/teto térmico — nenhuma escolha
  existente some.
- `PadView`: construtor normaliza (48 não vira mais 60),
  linha do Quick Menu ganha o segmento `48`, toque cicla
  30->40->48->60; novo `setFpsCap` sincroniza a linha com o
  cap real do launch.
- `Launcher`: label `fps_40` nova nos 5 locales
  (pt-BR/en/es/zh/de, paridade conferida), ciclo
  60->48->40->30, hero/diag/extra de launch normalizados.
- `Re7Activity`: normaliza o cap do extra/pref e sincroniza
  o `PadView`.
- `android_main.c`: parse de `W64_FPS_CAP` aceita 40
  (assinatura do seed + diag honestos; `disp_hz` segue 60
  p/ 40, só 48 tem o reporting exato). Quem estiver em 40
  tem **um** reseed do `re7_config.ini` no primeiro boot —
  mesmo comportamento de qualquer troca de FPS hoje.
- Sem redesenho de UI (preview do Quick Menu é rodada
  separada): só um segmento a mais na linha existente;
  largura estimada cabe no card, confirmar no preview.

### Linhas de log para conferir no aparelho

- Com cap 40 ou 48: `[diag] Render: ... | FPS cap: 40`
  (ou 48) — antes 40 aparecia como 60.
- Quick Menu com perfil Balanced (48): linha mostra
  `[ 48 ]`, não `[ 60 ]`; toque vai p/ 60, não p/ 30.
- Troca no Quick Menu: `[dxgi] frame pacer cap set live: N fps`
  com N no domínio; relaunch mantém o mesmo N no diag.

### Testes locais desta rodada

- `tools/TestFpsCap.java` novo (padrão dos outros Test*):
  normalize/ciclos completos. **Sem javac/SDK Android
  local**: não executado aqui nem afirmado build Gradle;
  lógica espelhada em harness Python (normalize/next/prev,
  incluindo empates 35->30 e 44->40) — OK.
- Consistência de fonte por script: domínio igual em
  `FpsCap`/labels do PadView/parse nativo, coerção antiga
  removida, `fps_40` nos 5 locales com conjuntos de chaves
  idênticos (375 chaves), XML parse OK.
- `python3 tools/audit_clean_tree.py` e `git diff --check`:
  ver commit. Prova de build é CI, só quando o Eai mandar
  subir. Sem bump, sem push.

### Regras conferidas no diff final

Diff só Android Java/strings + 1 linha de parse em
`android_main.c` + teste + esta seção. Rodadas anteriores
intactas (anisotropia 1, `invariantPosition=False`,
`samplerLodBias=0.00`, `useEarlyDiscard=False`,
`HP_STEAM_RSCACHE`, áudio `submit_ovf`),
ResizeBuffers/swapchain/resolução/SurfaceView/`re7.exe`
intocados, codegen JIT intocado, GPL off, VRAM 1800,
`minSwapchainLatency=False`, ADPF/MP4/`mali_crash_log.txt`
intactos, 4 suspeitas desligadas por default, launcher
background/música/estilo/modelo antigo intactos, animações
sem gate de animation scale.

## Quick Menu (2026-12-17, um item — ticker ao abrir drawer pelo Editar Layout)

### Prévia e auditoria

- Prévia rotulada (NÃO é screenshot do aparelho) fora do repo:
  `~/workspace/re7-previas-quickmenu-20261217/`
  (`quick-menu-preview-2400x1080.png` + README com geometria
  extraída do `PadView.java`, largura da linha FPS
  `30 | 40 | [ 48 ] | 60` conferida nos 5 locales sem corte
  em 2400×1080 landscape, e auditoria de screenshot/exit/
  save-cache/gesture navigation). Nenhuma mudança visual
  nesta rodada; estilo/fundo/música do launcher intactos.
- Ressalvas registradas sem fix (redesenho, rodada própria):
  linhas de ~37,4px são alvos de toque baixos (15 linhas em
  1008px não cabem em 48dp cada); canvas sem
  contentDescription/TalkBack e texto em px ignora fontScale.

### Defeito e fix (único item)

Abrir o drawer pelo gear dentro do modo Editar Layout
(`PadView.java`, ramo `editMode` de `onTouchEvent`) fazia
`drawerOpen=true` sem religar o `fpsTicker`, ao contrário
dos outros dois caminhos de abertura (mouse:
`if (drawerOpen) { removeCallbacks(fpsTicker);
postDelayed(fpsTicker, 250); }`; toque normal `h == -5`:
mesmo par). Como o ticker só se reagenda enquanto
`showFpsOverlay || drawerOpen`, com o HUD de FPS desligado
ele não rodava: o feedback "Salvo!" (2,5s) e o label de
exit armado (3s) não expiravam na tela — defeito de
feedback, não de ação (o toque já respeitava os prazos).

Fix de 2 linhas, sem mudança visual, espelhando os outros
caminhos:

```diff
                 if (gearBtn.contains(tx, ty)) {
                     drawerOpen = true;
                     dragTarget = -99;
                     saveLayout();
+                    removeCallbacks(fpsTicker);
+                    postDelayed(fpsTicker, 250);
                     invalidate();
                     return true;
                 }
```

### Testes locais desta rodada

- Consistência de fonte: os 3 caminhos que fazem
  `drawerOpen=true`/`!drawerOpen`→aberto agora religam o
  ticker com o mesmo par remove/postDelayed(250).
- `python3 tools/audit_clean_tree.py` e `git diff --check`:
  ver commit. **Sem javac/SDK Android local**: build não
  afirmado; prova é CI, só quando o Eai mandar subir a
  fila. Sem bump, sem push nesta rodada.

### Regras conferidas no diff final

Diff só `PadView.java` (+2 linhas) + esta seção.
`samplerLodBias=0.00`/`useEarlyDiscard=False` intactos,
ResizeBuffers/swapchain/resolução/`re7.exe` intocados,
4 suspeitas desligadas por default, launcher
background/música/estilo/modelo antigo intactos, nenhuma
string nova (localização inalterada).

## Mods/Imagem (2026-12-17, um item — gate CI dos assets do launcher)

### Auditoria (evidência, antes do diff)

- **Assets do launcher íntegros hoje** (decode local das partes
  base64, sem baixar/incluir binário novo): vídeo de fundo
  `launcher_bg.mp4.b64.part01..04` = 5.524.453 bytes exatos
  (= `EXPECTED_BYTES`, `LauncherVideoBackgroundView.java:84`),
  magic `ftypisom`, sha256 `362065af…d8d8`; foto aprovada
  `hero_house.webp.b64` = 896.336 B, `RIFF/WEBP`, sha256
  `c3de59ce…5330`; piano 138.424 B e vento 311.708 B, ambos
  `OggS`. Fundo/música/estilo/modelo antigo intocados; nenhuma
  aproximação vetorial, nenhuma imagem nova — preview não se
  aplica (zero mudança visual).
- **Fallbacks de runtime já existem e são silenciosos**: vídeo
  falha → foto animada (`handleError`/decode com 1 retry);
  foto falha/OOM → fill noturno + fog/partículas
  (`HeroBackgroundView.ensureBitmap`); cada camada de áudio
  falha sozinha e devolve o foco (`LauncherAmbientAudio`).
  Bom p/ nunca crashar — mas significa que asset
  ausente/truncado no APK **sobe sem ninguém notar** e lê como
  "a animação/música parou".
- **Defeito escolhido: o gate de CI do APK não conferia esses
  assets.** O passo "Verify APK contains all required native
  libs" (`.github/workflows/build-lazy-apk.yml`) já recusava
  APK sem libs, sem `assets/re7_mali_cache.zip` e sem qualquer
  parte do PanVK rc17 — mas nada conferia as 4 partes do
  vídeo, a foto, o piano ou o vento.
- **Cache embutido**: CI baixa do Drive, valida tamanho
  >100 MB, normaliza ZIP/TAR, exige payload `re2jit-*.bin`
  >64 KiB, remove `precompile_all.cancel` e recusa APK sem o
  asset; runtime (`Launcher.maybeAutoImportEmbeddedCache`) só
  extrai sem cache JIT utilizável e sem import OK registrado,
  com staging/rollback e sem sobrescrever `dxvk269_cache`
  quente. Sem defeito defensável nesta rodada. Cache v5 segue
  preservado (migração v5→v8 + fallback AOT,
  `jit/src/cache.rs:28-55`); limpeza opt-in continua proposta,
  **nada apagado automaticamente**.
- **Mods: não existe sistema de mods no RE7.** Busca por
  mod/modloader/pasta de mods em Java/nativo/runtime: só
  `[mod] LoadLibrary` (log de módulo Win64, outra coisa). O
  jogo lê a instalação do próprio dono (`re7.exe` +
  `re_chunk_000.pak`, `GameImporter.java:31-32`); não há hook
  de overlay de pak nem pasta de override. Textura do RE6
  segue halted e não se confunde com isto. Nenhum binário
  comercial/mod de terceiro baixado ou incluído.

### Feito (único item)

Gate no passo de verificação do APK (mesmo padrão do PanVK):
presença **e tamanho decodificado exato** dos 7 arquivos
base64 do launcher (vídeo 5.524.453 B somando as 4 partes,
foto 896.336 B, piano 138.424 B, vento 311.708 B). Trocar
vídeo/foto/música do dono atualiza esses números junto com
`EXPECTED_BYTES`/cache names — comentário no workflow diz
isso. Zero mudança de runtime/visual; sem string nova
(paridade de locales inalterada).

### Testes locais desta rodada

- Snippet idêntico ao do workflow rodado contra APK falso
  (zip com `assets/` do repo): íntegro → PASS; parte04
  truncada → rc=1 com bytes obtidos/esperados; foto ausente
  → rc=1 nomeando o asset. YAML do workflow parse OK.
- `python3 tools/audit_clean_tree.py` e `git diff --check`:
  ver commit. Prova de build é CI, só quando o Eai mandar
  subir a fila. Sem bump, sem push nesta rodada.

### Plano de mods seguro (só plano — nada implementado)

Pré-requisito honesto: **não há mecanismo provado** de
override de conteúdo do `re_chunk_000.pak` neste port; sem
prova (log/teste no aparelho) de que um pak extra ou pasta
`natives/` é lido pelo jogo, qualquer "suporte a mods" seria
chute. Se o Eai aprovar investigar, o desenho seguro é:
pasta própria fora da instalação (`user/mods/<nome>/`),
manifesto texto (nome, versão, autor/licença, lista de
arquivos), sha256 de cada arquivo conferido antes de ativar,
ativação opt-in um por vez, rollback = desativar/remover a
pasta (instalação original nunca é tocada/reescrita), e
recusa de binário sem licença/prova de origem. Primeiro
passo seria um teste mínimo de leitura (arquivo marcador),
não baixar mod de terceiro.

### Regras conferidas no diff final

Diff só `.github/workflows/build-lazy-apk.yml` + esta seção.
`samplerLodBias=0.00`/`useEarlyDiscard=False` intactos,
ResizeBuffers/swapchain/resolução/`re7.exe` intocados, GPL
off, VRAM 1800, 4 suspeitas desligadas por default, cache v5
preservado, launcher fundo/música/estilo/modelo antigo
intactos, animações sem gate de animation scale.

## Memória JIT (2026-12-17, um item — telemetria arena/cache no boot)

### Auditoria (evidência, antes do diff)

- **Cache v8 atual, v5 preservado/migra** (`jit/src/cache.rs:28-55`):
  v6/v7 só manifesto de VAs, nunca carregam; append cap já corrigido
  (`effective_cache_cap`, headroom 64 MiB, teto 1 GiB). Sem bump de
  cache nesta rodada — nenhuma decisão do dono para v9.
- **Achado de memória (não corrigido aqui, ver plano)**:
  `kept_raw` (`cache.rs`, load com `skip_existing`) só enche quando um
  bundle AOT carregou, mas aí copia **todos** os registros não-duplicados
  do cache mutável para RAM — pode chegar perto do cache inteiro
  (~382 MiB no aparelho) mesmo se `skipped_dups` terminar 0 e a
  compactação nem rodar. Pico exatamente no boot, somado à arena já
  preenchida + `pending_blob` de 16 MiB + BufReader de 4 MiB. Corrigir
  exige segunda passada em streaming na compactação (guardar só offsets
  pulados) — mudança no caminho de compactação sem teste no aparelho
  nesta rodada seria risco desnecessário; primeiro medir.
- **Arena sem telemetria**: slabs de 4 MiB append-only
  (`jit/src/arena.rs`, `WxArena`), nunca libera; nenhum log dizia
  mapped/used. Sem esse número, episódio de memshed não tem como
  separar footprint do JIT do resto do processo.
- **Precompile**: partition gated opt-in e backpressure já existem;
  nada de memória seguro novo sem tocar default/codegen.
- **Memshed** (`runtime/src/hp_wave3.h` + `android_main.c`): defaults
  no código são low=12%/high=18% (env `HP_MEMSHED_LOW_PCT` pode mudar;
  o "8%" do histórico não está no código — conferir no log
  `[wave3] contain ... memshed on (low X% high Y%)` do aparelho).
  Steps liberam pool de áudio → MF/WASAPI → `mallopt(M_PURGE)`; arena
  JIT/DXVK/guest deliberadamente intocados, e step 3 reporta
  `freed 0` por construção (purge não retorna bytes). Nada seguro a
  acrescentar: purgar arena ativa é proibido por desenho e correto.
- `scan_cache_file` aloca `rel_buf` por registro (churn no scan de
  migração/manifesto, teto 512 KiB/registro) — cosmético, não tocado.

### Feito (único item, só telemetria)

`WxArena::stats()` (slabs, mapped, used incl. padding/página selada) +
uma linha de log no fim do `open_and_load`:
`[jit] arena slabs=N mapped_mib= used_mib= tail_mib= kept_raw_mib= aot_loaded=`.
Zero mudança de codegen, formato, default ou comportamento; o
`kept_raw_mib` mede o achado acima no próximo boot com AOT. Teste novo
`arena_stats_report_mapped_and_used`.

### Plano v9 / kept_raw (só plano — nada implementado)

1. Com `kept_raw_mib` medido: se for grande, compactação em duas
   passadas (offsets pulados em `HashSet<u64>`, cópia em streaming com
   buffer limitado), atrás de kill-switch e com teste de equivalência
   byte-a-byte contra a compactação atual. Sem bump de cache.
2. v9 só com decisão do dono: gaps shift/POPCNT exigem codegen novo;
   desenho deve manter v5 migrando (ou declarar quebra explícita),
   v8 como manifesto/fallback, e bisect isolado — nunca junto de
   outra mudança de codegen.

### Testes locais desta rodada

- `cargo test` em `jit/`: 46 passed, 0 failed (inclui o teste novo).
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver commit.
  Prova de build é CI, só quando o Eai mandar subir a fila. Sem bump,
  sem push nesta rodada.

### Regras conferidas no diff final

Diff só `jit/src/arena.rs` + `jit/src/cache.rs` (log) + esta seção.
JIT-deep/direct-link OFF por default intactos, cache v8/v5 intactos,
`samplerLodBias=0.00`/`useEarlyDiscard=False` intactos,
ResizeBuffers/swapchain/resolução/`re7.exe` intocados, 4 suspeitas
desligadas por default.

## Hotpaths (2026-12-17, um item — pump de mensagens sem scan de timers vazios)

### Auditoria (core.c / user32 / k32 / dispatch, antes do diff)

- **Já feito, confirmado no código**: QPC CNTVCT, Tls/GetTickCount/QPF/
  LastError fast (classify_hle_fast, core.c), spin backoff + stats
  (k32_sync), lock-fast log/handle/XAudio/WASAPI/view, wave12
  timers/align64/yield, wave7 log early-out/XInput cache, dynprio,
  idle-poll (wave2), kind-cache COM (native_call.c), handle free-list.
- **Achado (corrigido aqui)**: `pump_ui_if_owner` (user32.c) roda em
  TODA chamada de PeekMessage/GetMessage/MsgWait na UI thread e
  incondicionalmente pegava `g_qmu`, lia `w64_now_ns()` e varria os 32
  slots de WM_TIMER — mesmo sem nenhum timer jamais criado (caso
  comum: RE Engine tem loop próprio; SetTimer é resquício Unity).
  Mutex esse disputado por `q_post` (input/áudio). Frequência real de
  Peek/frame no aparelho é desconhecida — por isso telemetria junto,
  sem claim de FPS.
- **Sem medição, não mexido**: dispatch() (core.c) — branch
  `g_slot_stat`, 2 leituras volatile de suspend, range-check nativo
  barato, `ht_lookup` com probe linear de comprimento desconhecido;
  não há contador sentinel/nativo/ht/thunk nem de probes. `q_take`
  ainda pega `g_qmu` por Peek e `q_take_locked` varre a fila linear.
  `w64_handle_get` lê sem lock (race pré-existente com close).
  `GetAsyncKeyState/GetKeyState/wnd()` já são array/aritmética puros.
- **Bug fora de escopo, só registrado**: `q_drop_wm_input_upto` usa
  `% 1024` onde a fila é `Q_CAP 4096` — com >1024 mensagens na fila a
  compactação endereça slots errados. Não tocado nesta rodada
  (correção de corretude merece rodada própria + teste).

### Feito (único item, gated)

Contador atômico de timers vivos (`g_timers_used`, escrito só sob
`g_qmu` em SetTimer/KillTimer via transições puras de
`runtime/src/hp_hotpath.h`); pump pula lock+clock+scan só quando o
contador lê exatamente 0. Callback do host (input) roda sempre —
latência de input inalterada. Corrida: SetTimer em voo pode cair
depois da leitura; esse pump pula e o próximo gera o WM_TIMER (mesma
classe de atraso de um SetTimer logo após o scan antigo). Contador
negativo (bug de contabilidade) nunca pula. Kill-switch
`HP_PUMP_TIMER_FAST=0` restaura o scan incondicional exato.
Telemetria `HP_HOTPATH_STAT=1` (default off, custo zero): contadores
pump_calls/pump_skipped_empty + timers_used na linha `[hotpath]`, na
cadência do `[idle-poll]`; silêncio = stat off.

### Medição local (host x86, não é FPS)

Microbench do caminho vazio: scan antigo ~49,5 ns/chamada → fast
~1,6 ns/chamada. No Mali mutex+clock tendem a custar mais, mas o
ganho real depende de Peek/frame — medir no aparelho com
`HP_HOTPATH_STAT=1` (+ `W64_GLSTAT=1` p/ PeekMessage calls/frame e
`W64_PROF=1`) antes de qualquer próximo passo em dispatch/q_take.
Plano se pump_calls/frame for alto: contador por-thread gated em
dispatch (categorias + probes ht) e/ou `g_qn` atômico p/ Peek vazio
sem lock — só com o número na mão.

### Testes locais desta rodada

- `tools/test_hotpath.c` novo: falha-antes confirmada (header
  inexistente, rc=1), depois OK sob ASan+UBSan (decisão de skip,
  transições Set/Kill, contabilidade de loop simulado).
- Regressão vizinha: test_wave2 e test_wave7 OK (ASan+UBSan);
  `cc -fsyntax-only` em user32.c limpo (1 warning pré-existente em
  cpu64.h, fora do diff).
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver
  commit. Prova de build é CI, só quando o Eai mandar subir a fila.
  Sem bump, sem push nesta rodada.

### Regras conferidas no diff final

Diff só `runtime/src/hp_hotpath.h` (novo) + `runtime/src/user32.c` +
`android/native/android_main.c` (log) + `tools/test_hotpath.c` +
esta seção. 4 suspeitas desligadas por default intactas, codegen JIT
intocado, `samplerLodBias=0.00`/`useEarlyDiscard=False` intactos,
ResizeBuffers/swapchain/resolução/`re7.exe` intocados.

## DRS gated (2026-12-17, sombra apenas — DRS ativo NÃO implementado)

### Veredito e regra

DRS ativo **não** foi implementado, nem como default nem atrás de
toggle: DRS por definição mexe em resolução dinâmica, e a regra
absoluta do Eai é nunca mexer em ResizeBuffers/swapchain/resolução/
SurfaceView sem ordem explícita dele para essa parte. Esta rodada
entrega só (a) a auditoria de onde um DRS poderia entrar, (b) o
desenho gated seguro para quando/if ele autorizar, e (c) a telemetria
que faltava e que não toca resolução: um controlador **sombra**
(`HP_DRS_SHADOW=1`, default OFF) que loga o que o DRS *teria feito*.

### Auditoria: escala atual, presets, pacer (antes do diff)

- **Já há três reduções empilhadas no perfil do Eai.** Preset Mali
  G99 (`Launcher.java:860` `applyMaliG99Preset`): res `540`, preset
  `low`, interlaced `on`, 30 FPS, VRAM 1800. A superfície é fixada
  uma vez no boot (`Re7Activity.java:478` `setFixedSize(sw,sh)` +
  `W64_RENDER_SIZE`): 540/full no aparelho dele = render `960x432`.
  Por cima, o seed Mali (`android_main.c:1003-1004`) liga
  `RenderingMethod=Interlaced` (checkerboard) e
  `ImageQualityRate=0.7`. Ou seja: o ponto de partida já é baixo;
  um DRS só teria para onde descer borrando mais (85/70/55% de um
  alvo já reduzido) — teto de ganho pequeno e custo visual certo.
  Balanced (720/auto/48/VRAM 2048) é o outro preset; nenhum preset
  muda resolução em runtime.
- **Onde um DRS poderia entrar — todos proibidos sem ordem dele:**
  1. `setFixedSize` ao vivo na SurfaceView: resize de superfície →
     recriação de swapchain no SDL/DXVK, risco direto de tela
     preta/pequena (a saga 0.5.15/0.5.16 mostrou presents vivos com
     conteúdo preto), e dessincroniza `g_sw/g_sh`, modos do user32 e
     mapeamento de toque, que são lidos uma vez no boot.
  2. `ImageQualityRate`/`RenderingMethod` no `re7_config.ini`: o
     seed só escreve quando a assinatura `.cfg_re7_v2` muda e o
     guest lê no boot; editar ao vivo não tem efeito até reiniciar
     — não é DRS, é troca de preset com restart.
  3. `ResizeBuffers` do guest via DXGI: proibido pela regra, sem
     exceção nesta rodada.
  4. Escala interna no DXVK: não existe knob disso na árvore; criar
     um é mexer em render target/swapchain por outro nome.
- **Pacer**: `pace_frame_if_capped()` (`gfx/hp_d3d11.cpp:869`), cap
  único {30,40,48,60} lido ao vivo (`effective_fps_cap`, Quick Menu
  retargeta). O sono do pacer já é medido separado (`pace`), então
  folga real no cap aparece como `pace%` alto mesmo com dt = alvo.
- **Telemetria que já existe**: sim, `pres%` já existe —
  `[spike-prof] 150f ... share% cpu=... pres=... gate=... pace=...
  pipe=... susp=... | dom45 ... | th_hot=%` (`hp_d3d11.cpp:1078`),
  mais `[stutter]` p50/p95/p99/buckets, `[spike]` com `dom=`,
  dynprio/auxgate com histerese de FPS e ADPF. Não faltava contador
  de present.
- **O que faltava** (e não toca resolução): (1) ninguém registrava se
  um controlador DRS teria ajudado ou só oscilado, nem separava
  janela lenta pres-bound (menos pixel poderia ajudar) de CPU/IO-bound
  (não ajudaria); (2) tempo de GPU puro separado da espera dentro do
  Present continua inexistente — `pres` mistura GPU + fila/apresentação,
  então mesmo o sombra é evidência de *candidatura*, não prova de
  ganho; (3) a janela de 150f é lenta para DRS real (~5 s a 30 fps,
  ~7,5 s a 20 fps): serve para sombra, um DRS real precisaria de
  janela de 30-60f e reagiria pior a spikes de IO/compilação.

### Feito (único item, telemetria sombra gated)

`runtime/src/hp_drs_shadow.h` (lógica pura, sem globais) +
ligação mínima no agregador de 150f existente + `tools/test_drs_shadow.c`:

- Steps hipotéticos 100/85/70/55% do render atual — **nunca aplicados**.
- Desce 1 step só após 2 janelas seguidas de overload (dt médio
  >115% do alvo do cap, `pace<5%`) pres-bound (`pres>=40%`); o
  formato do teste do Eai na 0.5.21 (~20,8 fps fora da mansão,
  pres 58-62%) desceria. Overload CPU-bound (`cpu>=50%`, `pres<40%`)
  nunca desce (`hold_cpu`); janela gate-bound (`gate>=20%`, pausa/
  sem superfície) segura e zera streaks; piso em 55% (`hold_floor`).
- Sobe 1 step só após 4 janelas de folga (`pace>=15%` ou dt
  <=92% do alvo) + cooldown de 2 janelas após qualquer mudança;
  carga alternada não oscila (teste com 50 alternâncias: 0 mudanças).
- Log (só com `HP_DRS_SHADOW=1`, default OFF, custo zero desligado
  além do check de env já cacheado no caminho do Present):
  `[drs-shadow] would_scale=85% step=1/3 reason=down_gpu changes=N
  cap=30 avg_dt=.. target=.. share% pres=.. cpu=.. pace=.. gate=..
  (SHADOW ONLY: no resolution/swapchain change, HP_DRS_SHADOW=0 off)`.
  `changes=` é o medidor de oscilação da sessão inteira. Se
  `HP_STUTTER=0` e `HP_SPIKE_PROF=0`, ligar o sombra religa só a
  medição de tempos do agregador (nenhum comportamento muda).

### Desenho gated seguro (só plano — exige ordem explícita do Eai)

1. **Kill-switch proposto**: `HP_DRS_ENABLE` default `0`, opt-in
   separado e nomeado — nunca reaproveitar `HP_DRS_SHADOW`, para o
   opt-in de telemetria não virar ativação real num update futuro.
   Sem o env, o caminho é byte-a-byte o atual.
2. **Mecanismo menos arriscado primeiro**: trocar só o step no boot
   seguinte (preset dinâmico entre sessões, via seed/superfície no
   boot como hoje) antes de qualquer resize ao vivo. Resize ao vivo
   (superfície ou ResizeBuffers) só com ordem explícita nomeando
   esse mecanismo, bisect isolado, nunca junto de outra mudança.
3. **Limites**: piso 70% na primeira versão real (55% de 960x432
   interlaced/IQR 0.7 é borrão sem ganho provado), 1 step por vez,
   cooldown >=2 s, nunca descer em janela CPU/IO/gate-bound, voltar
   a 100% em menu/loading/cutscene e ao trocar de cap no Quick Menu.
4. **Riscos nomeados**: tela preta com presents vivos (conteúdo não
   acompanha a swapchain nova), imagem pequena/deslocada (superfície
   menor que o layout), toque dessincronizado (`g_sw/g_sh` do boot),
   TAA/checkerboard do Interlaced quebrando na troca de escala
   (fantasma/branco — mesma família do bug já corrigido, sem tocar
   `samplerLodBias=0.00`/`useEarlyDiscard=False`), e oscilação
   visível de nitidez a cada step.
5. **Teste A/B (um só, essencial)**: mesma rota/trecho pesado
   (exterior da mansão), A = sombra ligada sem DRS (baseline:
   `would_scale`/`changes`/`pres%`/p95), B = DRS real ligado se um
   dia autorizado. Critério prévio: só vale se p95 e dt médio
   caírem sem tela preta/pequena e sem `changes` alto; se o sombra
   mostrar maioria `hold_cpu`, o DRS nem deve ser proposto.

### Testes locais desta rodada

- `tools/test_drs_shadow.c` novo: falha-antes confirmada (header
  inexistente), depois OK sob ASan+UBSan (descida pres-bound + piso,
  nunca desce CPU/gate/inválido, subida com folga, anti-oscilação).
- Header também compilado como C++17 (`-Wall -Wextra -Werror`);
  regressão vizinha `test_hotpath` OK. `gfx/hp_d3d11.cpp` não
  compila local sem `build/dxvk-src` (ausente neste clone) — prova
  de build é CI, só quando o Eai mandar subir a fila. Sem bump,
  sem push nesta rodada.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver commit.

### Regras conferidas no diff final

Diff só `runtime/src/hp_drs_shadow.h` (novo) + `gfx/hp_d3d11.cpp`
(telemetria gated, default OFF) + `tools/test_drs_shadow.c` + esta
seção. DRS ativo não implementado; ResizeBuffers/swapchain/resolução/
SurfaceView/`re7.exe` intocados; `samplerLodBias=0.00` e
`useEarlyDiscard=False` intactos; 4 suspeitas desligadas por default
intactas; VRAM 1800, `gplAsyncCache=False`,
`minSwapchainLatency=False`, ADPF e `mali_crash_log.txt` intactos.

## Fila faltantes 0.5.23+ (2026-12-17, build única final, sem push/bump)

Commits locais separados por item (bisect/auditoria), entrega acumulada
para UMA build final quando o Eai mandar subir. Swapchain 3
buffers/FIFO: RECUSADO pela regra permanente (ResizeBuffers/swapchain/
resolução nunca sem ordem explícita nomeando isso) — não implementado.

### Item 1 — NPE Launcher (varredura completa, 2ª passada)

A 1ª passada (38428e1) já normalizava Intent/extras em
Launcher/Re7Activity onCreate/onNewIntent/onActivityResult e guardava
ClipData/metaData/messagebox. Varredura nova de todas as Activities
(Launcher, Re7Activity, SDLActivity) + receivers achou buracos reais
restantes, corrigidos:

- `HIDDeviceManager`: receivers USB/Bluetooth faziam
  `intent.getAction()` + `action.equals(...)` sem guard — Intent/action
  nulos = NPE. Agora guard + `CONSTANTE.equals(action)`.
- `SDLActivity.messageboxShowMessageBox`: arrays nulos vindos do JNI
  NPEavam em `buttonFlags.length`; a checagem de tamanho usava `&&`
  (mismatch parcial passava). Agora null/mismatch = -1.
- `messageboxCreateAndShow`: `colors` com 1-4 elementos = AIOOBE
  (só null era guardado). Agora `<5` vira default.
- `getManifestEnvironmentVariables`: `applicationInfo` nulo / chave
  nula no metaData NPEavam. Guardados.
- `Launcher.normalizeIntent`: extras não-desparceláveis
  (BadParcelableException) agora são substituídos via
  `replaceExtras(new Bundle())` (não `putExtras`, que faz putAll
  sobre o Bundle ruim e pode re-disparar unparcel — correção do
  revisor) com log `[npe-guard]`; a linha de evidência usa
  `extrasState()` guardado, que reporta `extras=bad(...)` sem
  re-lançar nem mascarar.
- `onRestoreInstanceState` explícito null-safe em Launcher e
  Re7Activity (+ `onSaveInstanceState` no Re7Activity); não existia
  nenhum no app. Restore real continua no onCreate guardado.
- Evidência p/ o próximo log: `[npe-guard] Launcher.onActivityResult
  req=.. res=.. data=uri|empty extras=present` (idem Re7Activity).
  Se `fail in deliverResultsIfNeeded ... Bundle.getString on null`
  aparecer ANTES dessa linha, disparou dentro da entrega do framework
  (HyperOS), antes do nosso callback — nenhum código do app chama
  `Bundle.getString` (grep: só comentários). Não promete silenciar
  essa linha; garante que nosso lado nunca é o null.

Testes: parse-check JavacTask dos 4 Java tocados OK; grep
Bundle.getString vazio; audit PASS; diff-check limpo. Sem SDK Android
local: compilação completa é CI da build única.

### Item 2 — memshed wave3 real (<12% MemAvailable, 2ª passada)

A 1ª passada (9f1f64e) já liberava steam-rs/fileobj/prefetch-cut/
io-shrink25/purge medido/rearm60s. Auditoria dos buffers próprios
restantes: pools audio/MF/WASAPI, steam RS, io_cache e fileobj já
eram alcançados; JIT `kept_raw` é transitório do load (dropado ao
fim, não retido); arena JIT/DXVK/guest são ativos — intocados.
Faltavam dois caminhos, implementados:

- **Dircache shed** (`hp_dircache_shed()`, hp_wave13.h): passo 2 do
  memshed agora também derruba stat/listings e libera o heap das
  listings (bytes reais contados; tabela stat é BSS, não conta).
  Dircache continua OFF por padrão (suspeita tela-preta) — shed só
  libera se um bisect religou; nunca religa nada. Log do passo vira
  `parts a+b+c+d+e`.
- **Trim-trigger**: `onTrimMemory` era só telemetria. Agora
  `nativeMemoryEvent` com trim>=15 (RUNNING_CRITICAL), >=40 ou
  low_memory roda os mesmos 3 passos na hora (não espera o tick de
  2 s nem o limiar de 12%), rate-limit 60 s, kill-switches
  `HP_MEMSHED=0` / `HP_MEMSHED_TRIM=0` / `HP_MEMSHED_REAL=0`
  (passos antigos). Linha: `[wave3] memshed trim-trigger level=..`.

Recusado com evidência: `posix_fadvise(DONTNEED)`/`MADV_DONTNEED`
sobre arquivos do prefetch/pak — page cache limpo já conta como
reclaimable no MemAvailable, forçar drop não sobe o número e ainda
cobra re-leitura via FUSE no caminho do pak (piora IO). Madvise só
em páginas próprias já é o purge do allocator (passo 3 medido).

Testes: test_wave13 novo `test_memshed_shed` falha-antes (link
error) → passa (ASan/UBSan; freed>0, stat fresco pós-shed, 0 honesto
quando vazio); test_wave3 e test_io_cache regressão OK;
syntax-check k32_file.c OK; audit PASS. Sem promessa de FPS: no
cenário padrão (pak/dircache off) o ganho é shed mais cedo no sinal
do sistema + os ~5,5 MiB do steam-rs da 1ª passada.

### Item 3 — 4 suspeitas tela-preta: auditoria uma por vez, defaults NÃO religados

Veredito: **nenhuma religada por padrão** (sem bisect no celular,
religar = repetir o erro 0.5.15/0.5.16). Defaults conferidos:
`env_from_property()` → `black_screen_suspects_defaults()` no início
do SDL_main, antes de qualquer uso (flags cacheadas leem depois);
JIT-deep unset=off (OnceLock), direct-link exige deep E
`W64_JIT_DIRECT_LINK!=0`. Linha `[tela-preta] suspects effective:`
agora inclui `W64_JIT_DIRECT_LINK=`.

Auditoria + defeitos corrigidos (gated continua gated):
- **W64_JIT_DEEP/DFE**: `compute_live_flags` parava o fixpoint em
  32 passes — subestimar liveness = flag viva tratada como morta e
  producer gated fora (mecanismo plausível p/ corrupção guest em
  mega-função). Agora itera até convergir (monótono) e, se não
  convergir, tudo vivo. CALL/RET/barreiras, ADC/SBB (CF lido via
  rflags_read, OF/AF conferidos), shift CL=0 (select preserva
  ZF/SF/PF/CF), fusão arith+Jcc (cc 0-15 conferidos p/ logic;
  Add/Inc/Dec só ZF/SF) — sem defeito achado nesses. ROL/ROR não
  setam CF/OF e shift count=1 não seta OF: pré-existente (0.5.13
  também), fora do escopo da suspeita, registrado.
- **Direct-link/arena**: validação (resume_pc+target+gen), tag
  has_eh no bit0 (alinhamento 16), flush icache dc cvau→dsb ish→
  ic ivau→dsb ish+isb corretos. Defeito: `WxArena::emit()` morto
  mas armado — flip RW na página da cauda, que pode conter código
  publicado executando em outra thread. Agora delega p/ emit_live
  (página nova). Callee-saved host X19-X28/D8-D15: backend
  Cranelift AAPCS, sem asm manual além do clear_icache
  (preserves_flags, sem clobber).
- **HP_NEON_COPY**: blocos 64B leem tudo antes de gravar, tail
  sobreposto, overlap próximo (<64) cai p/ libc, n<64 carrega os
  dois 16B antes de gravar. Defeito de borda: `range_overlap` com
  wrap perto de UINTPTR_MAX classificava errado — agora wrap =
  overlap = libc (teste novo). Host x86 testa fallback, NÃO o
  caminho NEON aarch64: continua gated.
- **HP_IO_CACHE/HP_DIRCACHE**: offsets uint64/block 256KiB, hit
  copia sob mutex, fill com gen-check (invalidação em escrita de
  save/pak derruba e impede ressurreição), dircache TTL+gen+
  invalidação nas mutações próprias. Defeito de borda:
  `off+want` podia wrap com want gigante do guest — agora
  `want > file_size-off` (overflow-safe). Save memcache do
  io_cache continua master-off junto; steam RS é outro cache,
  ligado e já auditado.
- **Cache v9: NÃO.** v8 + arquivo `d1` separado p/ deep já isolam
  registros suspeitos; v5 migra e v6/v7 nunca carregam. v9
  apagando v5/v8 destruiria o cache quente provado sem ganho —
  recusado, nada apagado automaticamente.

Bisect (quando o Eai mandar, um por vez, nesta ordem):
`HP_NEON_COPY=1` → `HP_IO_CACHE=1` → `HP_DIRCACHE=1` →
`W64_JIT_DEEP=1` (direct-link junto; `W64_JIT_DIRECT_LINK=0`
isola). Prova por sessão: imagem + RemoteStorage #13 completo +
linha suspects effective com só aquela =1.

Testes: `cargo test` jit 46/46; test_wave13 (overlap wrap novo) e
test_io_cache OK ASan/UBSan; audit PASS.

### Item 4 — GPU Mali: shadow/volumetric 0.5x + FP16 RelaxedPrecision

Feito (seguro/testável):
- **Shadow**: seed `mali_defaults` (low-RAM, não-high) agora força
  `ShadowQuality=LOW` também no balanced (antes MIDDLE; preset low
  do Eai já era LOW, com DynamicShadowEnable=false +
  ShadowCacheEnable=true). É a forma segura de "shadow downscale":
  a engine dimensiona os próprios alvos. Sem bump de assinatura —
  config existente preservada, vale em seed novo/troca de preset.
  Log do seed agora mostra `shadow=LOW`.
- **FP16 auditoria no prepare_269.py**: passo final que varre a
  fonte DXVK buscada pelo CI e imprime file:line de todo site
  RelaxedPrecision/minPrecision (ou a ausência). Não altera fonte,
  não quebra build. Testado localmente com árvore fake (2 hits
  reportados) + py_compile.

Recusado/gated com evidência:
- **Downscale 0.5x de render target shadow/volumetric via
  intercept D3D11/DXVK**: hp_d3d11.cpp é dispatch de thunks, não
  wrapper de device; encolher textura guest por trás dessincroniza
  GetDesc/viewport/scissor/mips e não há como identificar o passe
  volumétrico sem heurística frágil. Mesma classe de risco de
  mexer em resolução. Não implementado.
- **Volumetric**: sem chave INI verificada no seed (EffectVolume
  0.3 é o que existe; semântica não provada) — inventar chave é
  proibido pela regra do seed. Não mexido.
- **FP16 forçado**: sem chave dxvk.conf evidenciada neste backend
  (busca na referência não achou `d3d11.relaxedPrecision`; casa só
  emite chave com evidência) e a fonte DXVK é externa (third_party
  é symlink pendurado neste clone, CI busca) — patch cego no
  compilador DXBC→SPIR-V quebraria a build única ou viraria no-op
  silencioso. Caminho: log do CI com os sites da auditoria →
  patch verificado e gated numa próxima rodada.
- `samplerLodBias=0.00` / `useEarlyDiscard=False` intactos; nenhum
  mip-bias novo.
