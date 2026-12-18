# Build 6.0.4 / code 71 — DXVK 3.2.1 + FristOneRR definitivos, kfail470, uclamp/worker-boost, PeekMessageW fast-path

Base: `exp/integra-fila-0516` @ `494f37e` (6.0.3/code 70 local;
remoto `aaf4dc7` difere só em `.github/workflows/build-lazy-apk.yml`,
preservado intacto — este commit não toca workflows).
Ordem do Eai após a sessão provada da 6.0.3 (DXVK 3.2.1 + PanVK
FristOneRR v4.0.1 Mesa 27.0.0, preset low, 960x432, ~5,7 min de
gameplay, save completo, sem crash/DEVICE_LOST): "Deixe as novas
dxvk e driver como definitivas" + correções seguras de
estabilidade/CPU. **Sem push/CI nesta etapa** (ordem posterior do
dono: não subir; upload só com ordem explícita dele). Commit local
pronto pra revisão independente.

Valores travados intactos: `samplerLodBias=0.00`,
`useEarlyDiscard=False` (2.6.9; chave inexistente na 3.2.1, não
inventada), VRAM 1800, GPL off. Flags tela-preta OFF por padrão
intactas: `W64_JIT_DEEP`/`W64_JIT_DIRECT_LINK` fora (gate JIT),
`HP_NEON_COPY=0`, `HP_DIRCACHE=0`, `HP_IO_CACHE=0` via setenv
explícito. Cache re2jit-v8 intacto, nada apagado.
ResizeBuffers/resolução/SurfaceView/swapchain intocados
(`HP_SWAPCHAIN_MAX3` como estava), `re7.exe` intocado. Bump único
6.0.4/code 71.

## A) Padrão definitivo 3.2.1 + FristOneRR, com fallback — FEITO

- DXVK padrão: pref ausente = `3.2.1` (Launcher/Re7Activity todos
  os defaults), preset `mali_g99` escreve `3.2.1`
  (`MaliPreset.DXVK_VER`), loader nativo com request vazio/
  desconhecido = `libhp_dxvk_321.so`. Escolha explícita gravada
  sempre vence (quem gravou 2.6.9 continua em 2.6.9 até trocar ou
  reaplicar o preset). Balanced mantém 2.6.9/2 threads (perfil
  alternativo, fora da ordem).
- Driver Auto no Mali: cadeia nativa **importado (instalado
  deliberadamente, PanVK preferido) > FristOneRR v4.0.1 embutido
  > faux123 rc17 embutido > System**. Sem importado (caso do Eai),
  Auto = FristOneRR. Explícitos novos/velhos selecionáveis no
  ciclo do launcher: Auto → Turnip → System → FristOneRR →
  **faux123 rc17 (novo modo explícito `bundled:panvk-faux123-rc17`)**
  → custom. Explícito FristOneRR tem fallback rc17; explícito rc17
  não tem fallback FristOneRR (quem escolhe rc17 geralmente é
  porque o FristOneRR falha ali). Nada apagado: 2.6.9, 1.9.2,
  1.10.3-async, rc17, Turnip, System, custom continuam.
- Fallback de carga/probe/device: `vk_driver.cpp` virou cadeia de
  candidatos. Candidato que falha dlopen/adrenotools/probe cai pro
  próximo. Quando DXVK 3.2.1 é pedido, o probe também verifica os
  requisitos duros da 3.2.1 (Vulkan 1.3 + `VK_KHR_load_store_op_none`,
  `VK_KHR_maintenance5/6`, `VK_EXT_depth_clip_enable`,
  `VK_EXT_robustness2` — `VP_DXVK_requirements.json`/
  `ENABLE_EXT(...,true)` da árvore pinada): candidato sem eles é
  rejeitado enquanto houver fallback; o último candidato é aceito
  e `android_main` rebaixa o backend pra **2.6.9 antes de qualquer
  criação de device** (`RE2_VK_DXVK321_OK=0`). Loader DXVK mantém
  fallback .so 3.2.1 → 2.6.9 → 1.9.2. Extração falhada: FristOneRR
  → rc17, rc17 → System, sempre logado, nunca driver meio-extraído.
  Limite honesto: falha de criação de device *dentro* do DXVK por
  motivo fora dos requisitos checados não troca backend no mesmo
  processo (o jogo já está rodando); o preflight cobre a classe
  conhecida (requisitos) + carga/probe.
- Logs de boot: `[driver] auto/effective selection: primary=…
  fallback=…` (Java), summary nativo `Vulkan driver: Bundled '…'
  (Mali auto default|fallback, …, fallback=yes/no)`,
  `[dxvk] effective backend=… requested=… fallback=… driver='…'`,
  `[dxvk] fallback: effective driver … lacks DXVK 3.2.1
  requirements; using DXVK 2.6.9` quando aplicável.
- Textos: `dxvk_321`/`drv_frist401` sem "experimental/teste",
  captions dxvk/driver e labels Auto atualizados, nova chave
  `drv_rc17` — 5 idiomas, paridade 417 chaves cada, XML válido.
- Prewarm do launcher extrai os dois drivers embutidos em
  Auto/FristOneRR (fallback pronto sem ANR no start).

## B) uclamp/prioridade/threads — FEITO

- `HP_UCLAMP` default **OFF** explícito (`setenv("HP_UCLAMP","0",0)`;
  no Android 16 do Eai sempre EPERM). Reativado manualmente via
  `debug.re7recomp.env HP_UCLAMP=1`, o primeiro
  EPERM/EACCES/EINVAL desliga pro processo (sem spam/retry).
- Guest workers: `setpriority(PRIO_PROCESS, tid, -8)` via
  `hp_worker_nice()` (hp_sched.h, host-testado): base normal/acima
  (≤0) sobe pra -8; base below-normal/idle (>0) respeitada exata;
  kill-switch `HP_WORKER_BOOST=0`; EPERM/EACCES desliga o boost pro
  processo, loga uma vez e aplica a base — sem crash. Máscara
  0x3c (CPUs 2..5) já vinha do `HP_TOPO` default ON, intacta.
  Sweep/protect/restore do dynprio usam o mesmo alvo boostado;
  modo demote (bisect) mantém semântica antiga.
- Compiler threads: preset mali_g99 `SHADER_THREADS="3"`, pref
  ausente = `"3"` (launcher/Re7Activity), default nativo
  `numCompilerThreads=3`; escolha explícita gravada vence. Botão
  cicla 3→2→4→3.

## C) kfail470 Kraid — FEITO (remap ancorado, gate por env)

- Onde intercepta: `prepare_321.py` step 14 patcha
  `src/dxgi/dxgi_format.cpp` da árvore v3.2.1 pinada
  (`83247ae0`), no construtor de `DXGIVkFormatTable`, ao lado do
  remap upstream A8→R8, usando o mesmo `RemapColorFormat`:
  com `HP_R11G11B10_RGBA16F=1`,
  `DXGI_FORMAT_R11G11B10_FLOAT -> VK_FORMAT_R16G16B16A16_SFLOAT`
  (swizzle alpha=ONE preserva o alpha implícito 1 do formato
  packed) e `FormatRaw R32_UINT -> R16G16B16A16_UINT` (view raw
  compatível com imagem de 8 B/texel; R32_UINT seria Vulkan
  inválido). Âncora exata: bloco A8 completo + include `<array>`.
- Gate: `android_main` liga `HP_R11G11B10_RGBA16F=1`
  (overwrite=0, kill-switch explícito vence) só no combo provado
  quebrado — Mali + driver efetivo FristOneRR
  (`RE2_VK_EFFECTIVE_NAME`) + DXVK 3.2.1, ou seja o perfil
  mali_g99 definitivo. rc17/2.6.9/não-Mali mantêm o formato
  packed. Log de boot mostra o estado do remap.
- Semântica: `GetPackedFormatInfo` continua reportando o formato
  packed de 4 B, então upload de dados iniciais mantém layout.
  **Correção do revisor:** upstream NÃO rejeita o par 4→8 B/texel
  em `formatsAreBufferCopyCompatible` (só depth/stencil), então
  sem patch upload/readback iriam pelo copy de hardware lendo/
  escrevendo 8 B/texel contra staging de 4 B/texel (corrupção).
  O step 14 ganhou patches companheiros: o par B10G11R11↔RGBA16F
  força os paths de conversão framebuffer/compute, e views de
  typed-buffer SRV/UAV + atributos de vértice usam o formato
  packed quando o tamanho do elemento difere do formato de cor
  remapeado. Mipgen suporta RGBA16F. Clear UAV zero e float
  exatos; único caso imperfeito:
  `ClearUnorderedAccessViewUint` não-zero em UAV R11 (bit-pattern
  packed não traduz 1:1) — sem view inválida, sem crash.
- Custo registrado: RGBA16F = 8 B/texel vs 4 B packed (**2x
  memória e banda** nesses targets HDR), aceito pra evitar o
  panic `-13`/Kraid-off. 2.6.9 intocada (patch só no prepare_321).

## D) Fast-paths HLE Win32 — FEITO (só o que faltava)

- Já existiam e **não foram duplicados**: `QueryPerformanceCounter`
  (`W64_HLE_FAST_QPC`), `QueryPerformanceFrequency` (`_QPF`),
  `GetTickCount64` (`_GET_TICK64`) no dispatch JIT zero-copy.
- Novo: `PeekMessageW/A` fila-vazia (`W64_HLE_FAST_PEEK_MSG` +
  early-out no HLE interpretado). Só retorna 0 sem lock/pump/sync
  quando provadamente vazio: espelhos atômicos seq_cst de
  `g_qn`/`g_quit` (escritos sob `g_qmu` em todos os sites de
  mutação), sem WM_TIMER vivo (timer devido é materializado pelo
  pump), sem host pump instalado (Android: NULL; desktop SDL cai
  pro caminho completo). Qualquer dúvida → dispatch HLE completo,
  semântica de fila/remoção/filtros intacta. Kill-switch
  `HP_PEEK_FAST=0`. Sem tocar no JIT (só classificação + case no
  dispatch C existente, padrão das waves anteriores).

## Testes locais (programador; CI é a prova de build)

- `prepare_321.py` contra a árvore real v3.2.1 pinada
  (`83247ae0`, clone em /tmp; stub só de glslangValidator e dirs
  de submodule): âncoras todas casaram, step 14 aplicado
  (grep confirma remap em `dxgi_format.cpp` preparado).
- Syntax-check host do `dxgi_format.cpp` patchado (defines/
  includes do CMake 321 + headers Vulkan/SPIRV/DirectX): limpo.
- Syntax-check `vk_driver.cpp` (stubs android/adrenotools +
  Vulkan-Headers, `RE2_ADRENOTOOLS`): limpo.
- Syntax-check `user32.c`, `core.c`, `k32_sync.c`,
  `native_call.c`, `w64_jit.c` (`W64_LAZY_JIT`): limpos.
  `android_main.c` não syntax-checado local (sem SDL3/Android
  headers neste ambiente); diff revisado manualmente.
- Host tests: `test_sched` (com asserts novos de worker-boost),
  `test_hotpath`, `test_wave12`, `test_wave2` — todos OK
  (ASan/UBSan). `TestMaliPreset.java` atualizado (3.2.1/3
  threads) mas **não executado** (sem javac neste ambiente).
- Strings: XML parseado, paridade 417/417 nos 5 idiomas.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS** (243 files
  clean), rodado antes do commit.
- Não rodado local: compilação Android/Java completa — CI/revisor
  cobrem quando o dono mandar subir. Build verde **não** é fato
  até o Actions rodar.

## Riscos / o que o teste no celular decide

1. FristOneRR como Auto + 3.2.1 padrão: provado na sessão 6.0.3
   com seleção explícita; Auto resolve pro mesmo driver, mas o
   primeiro boot 6.0.4 confirma no log (`primary=FristOneRR`,
   `fallback=no`, backend 3.2.1).
2. Remap RGBA16F: elimina o attachment B10G11R11 que panica o
   Kraid; custo 2x banda nesses targets pode custar FPS na área
   pesada (gargalo já era CPU 97–99%). Se a folhagem/céu mudar
   (alpha), kill-switch `HP_R11G11B10_RGBA16F=0` isola.
3. Nice -8 nos workers: pode dar EPERM (fallback automático pra
   base, logado) ou aquecer A55; `HP_WORKER_BOOST=0` isola.
4. 3 compiler threads: compete um pouco mais durante compiles em
   gameplay; escolha explícita 2 no launcher volta.
5. PeekMessageW fast-path: fila vazia é o caso quente do loop do
   jogo; qualquer regressão de input/timer, `HP_PEEK_FAST=0` isola.
6. Quem tem pref gravada antiga (dxvk 2.6.9, threads 2, driver
   explícito) **não** muda sozinho: reaplicar preset Mali ou
   trocar nos botões. Isso é deliberado (escolha explícita vence).

## Revisão independente (revisor, commit local adicional)

Veredito: **APROVADO com correções** (sem push/CI). Defeitos
achados no diff `0e6ff92` e corrigidos neste commit:

1. **DXVK 1.9.2 explícito quebrado**: o loader só chegava nele
   pelo default antigo; com default 3.2.1, pedir 1.9.2 carregava
   3.2.1. Branch explícito `1.9`/`192` adicionado
   (`native_call.c`).
2. **Remap R11G11B10 quebrava o invariante packed==imagem**
   (ver seção C corrigida): patches companheiros no
   `prepare_321.py` step 14 (buffer-copy conversion +
   typed-buffer/vertex packed). Âncoras validadas rodando o
   prepare contra a árvore pinada `83247ae0`;
   `dxgi_format.cpp`/`dxvk_context.cpp` preparados passam
   syntax-check host; srv/uav/device não syntax-checam neste
   ambiente (headers do subprojeto dxbc-spirv ausentes — mesma
   falha antes e depois do patch), código usa só APIs já usadas
   nesses arquivos (`LookupPackedFormat`, `lookupFormatInfo`).
3. **Probe/downgrade 3.2.1 não cobriam request ausente/
   desconhecido**, que o loader trata como default 3.2.1:
   predicado espelhando o parse do loader em `vk_driver.cpp` e
   `android_main.c`.
4. **`failureReason` sobrescrevia a causa específica**
   (requisitos 3.2.1/Turnip) com texto genérico no marker de
   falha: razões por candidato agora acumulam.
5. **Worker boost EPERM** nos caminhos sem registry
   (`HP_DYNPRIO=0`) não voltava pra base; log de negação
   faltando no branch overflow do registry. Corrigidos.
6. **Race benigna** no cache de config do PeekMessage
   fast-path: virou `_Atomic`.

Verificado pelo revisor: audit PASS (243), host tests
sched/hotpath/wave12/wave2 OK (ASan/UBSan), syntax-check host
de user32/core/k32_sync/native_call/w64_jit/vk_driver, strings
417/417 × 5 idiomas com format specifiers iguais, flags
tela-preta OFF e valores travados intactos no diff, workflows
intocados, bump único 6.0.4/code 71. Java não compilado (sem
javac/SDL3 no ambiente) — leitura cuidadosa apenas; CI decide.

Riscos restantes pro teste no celular: os 6 itens acima, mais:
upload/readback de textura R11 agora passa por texel-buffer
B10G11R11 nos paths de conversão (suporte do PanVK a
uniform/storage texel buffer nesse formato não provado; se
falhar, aparece só se o jogo fizer upload/Map dessa textura);
alpha armazenado no RGBA16F pode afetar blend com DST_ALPHA/
leitura UAV (SRV tem swizzle ONE); probe checa extensões +
Vulkan 1.3, não as features obrigatórias individuais.

## E) HP_TOPO_ADAPT — botão experimental, default OFF (fila 6.0.4, local)

Proposta `re7-topo-adapt-proposta-20261218.md` implementada como
botão liga/desliga, **desligado por padrão**, sem bump (continua
6.0.4/code 71), sem push/CI. Com o botão desligado o comportamento
de escalonamento é o da 6.0.4 atual (máscara worker 0x3c, workers
nice -8, main/present sem boost novo, áudio 0x03/-16); só os logs
ganham os campos `adapt=off`/`nice=`.

- **Botão**: Configurações → aba Performance, logo abaixo de
  "Limite adaptativo térmico" (mesmo padrão de linha+caption dos
  outros toggles; também entra no resumo de configuração ativa).
  Não foi pro Quick Menu: lá é canvas de ajuste ao vivo e este
  ajuste não aplica ao vivo — um lugar só, sem quebrar layout.
  Texto pt-BR: **"Workers nos núcleos fortes (experimental):
  Desligado/Ligado"**, caption explicando que vale no próximo
  início do jogo e pra testar a mesma cena ligado/desligado.
  Traduções: EN "Workers on Big Cores (experimental)", ZH
  "工作线程使用大核（实验性）", ES "Workers en núcleos potentes
  (experimental)", DE "Worker auf starken Kernen
  (experimentell)" + captions nos 5 idiomas (paridade 419/419,
  specifiers iguais, XML válido).
- **Pref/env**: pref persistente `topo_adapt` (default false),
  lida no boot do processo do jogo pelo `Re7Activity` e exportada
  como `HP_TOPO_ADAPT=1/0`; `debug.re7recomp.env
  HP_TOPO_ADAPT=1/0` continua vencendo (bisect/kill-switch sem
  rebuild) e o nativo tem `setenv("HP_TOPO_ADAPT","0",0)` de
  default. **Não aplica ao vivo**: afinidade/nice valem pras
  threads criadas na sessão; trocar o botão exige reiniciar o
  jogo (caption diz isso).
- **Ligado, só em 2+6 provado**: contagem sobre o mask allowed
  (cpuset sem um A76 → sem adapt), cluster intermediário recusa,
  capacidade desconhecida em CPU permitida recusa. Máscara do
  worker vira workers|big (**0xfc** no G99); big 0xc0 e áudio/IO
  0x03 inalterados. Fora de 2+6, máscara worker normal exata.
- **Hierarquia de nice junto (pré-requisito)**: áudio -16 (já
  existia) > game-main/present-submit **-12** em ladder verificada
  (-12→-8→-4, valor alcançado logado, caminho protected imune a
  `SetThreadPriority` do guest sobrescrever — inclusive com
  `HP_DYNPRIO=0`, onde o adapt se recusa a ligar porque sem
  registry/sweep o cap não é reaplicável) > workers **capados em
  alcançado+4, nunca abaixo de -8**, mesmo se o guest pedir
  HIGHEST (-10)/TIME_CRITICAL (-16), em todos os caminhos
  (registry, overflow, SetThreadPriority, registry-off, fallback
  EPERM, demote-bisect). Tudo atrás do botão: o -12 de
  main/present **não** liga sozinho com o botão desligado
  (padrão conservador; sem spill ele não foi A/B'd).
- **Acoplamento de falha**: nice do game-main aplicado primeiro,
  antes de qualquer worker existir, e o alcançado registrado; se
  o main não alcançar pelo menos **-8**, o adapt desliga nesta
  sessão (máscara worker normal, sem cap) e o log diz o motivo
  (`adapt=off reason=main_nice_X_above_-8`). Recusas idem:
  `not_2plus6`, `HP_TOPO_off`, `HP_AFFINITY=0`, `HP_DYNPRIO_off`.
  Se o present-submit alcançar pior que o main, o cap dos workers
  segue o pior dos dois (sweep do dynprio reaplica).
- **Logs pra prova do A/B**: `[affinity]` ganha `adapt=on/off` +
  `nice=` em toda linha; boost loga `nice_achieved` e
  `worker_cap` de game-main e present-submit; `[worker-boost]`
  loga `adapt=`, `nice_achieved`, `worker_cap`; mixer/pump de
  áudio logam `adapt=` + `nice_achieved`; boot loga
  `HP_TOPO_ADAPT=` efetivo. Sem esses campos o A/B não prova nada
  — com eles, prova máscara e nice alcançados de main, present,
  workers e áudio.
- **Testes host**: `test_sched` ganhou adapt 0xfc no perfil G99,
  4+4 == worker normal, homogêneo == worker normal, cluster
  intermediário recusa, allowed parcial (sem A76 recusa; sem CPU1
  adapt 0xf8 respeitando o mask; 3 little recusa), ladder/cap/
  session-gate e `NO_CAP` idêntico a `hp_worker_nice` pra toda
  base. Rodados e OK (ASan/UBSan, `detect_leaks=0` neste
  ambiente): test_sched, test_audio_prio, test_wave2,
  test_hotpath, test_wave12. Syntax-check host limpo:
  core/k32_sync/native_call/xaudio2/wasapi (warnings
  pré-existentes de cpu64.h/xaudio2). Strings 419/419 × 5.
  **Java/Android não compilado local** (sem javac/SDL3 neste
  ambiente) — compilação só o CI prova quando o dono mandar
  subir; o mesmo vale pra máscara/nice reais no aparelho.
- **Como testar A/B**: mesma cena pesada, mesma config; rodada 1
  botão desligado, rodada 2 botão ligado **reiniciando o jogo**
  entre elas. Conferir no log `adapt=on`, máscara worker 0xfc,
  `nice_achieved` de main/present (-12 esperado), worker_cap -8 e
  áudio -16; comparar FPS/frametime e underruns. Se o A/B ficar
  ambíguo, segundo teste com `HP_ADPF_MULTI=0` + adapt ligado
  (ADPF pode promover worker cedo demais).
- **Limites honestos**: ganho é **hipótese sem promessa** — o
  gargalo medido é serial (game-main 97–99% do frame), spill pode
  dar zero ou piorar (migração A55↔A76 esfria cache do JIT/heap).
  Nice -12 vs -8 não é barreira: worker vazando ainda leva ~29%
  do A76 disputado e 3 workers superam o main em peso CFS.
  EAS/PELT+ADPF podem promover cedo demais (calor/clock) ou tarde
  demais (ganho zero em burst curto). EPERM do -12 é hipótese até
  o log do celular mostrar o alcançado (nem o -8 foi provado no
  aparelho ainda). Threads fora do esquema continuam existindo
  (waitable-timer -12 irrestrito, internas do DXVK sem placement).
- **Correções do revisor independente** (commit local seguinte ao
  da implementação): threads criadas pelo main/present depois do
  boost herdavam nice -12 sem cap (tp-worker na máscara 0xfc,
  callbacks de timer/wait, profiler) — agora clampadas ao cap na
  entrada (áudio continua ladder -16 depois do clamp);
  present-submit não re-checa recusa nem desliga uma sessão já
  decidida com workers vazando (só o main decide; present aperta
  o cap pelo pior alcançado, com CAS); protect-self grava o nice
  alcançado da ladder (não o do momento da marcação, imune a
  `SetThreadPriority` entre ladder e marcação) e restaura esse
  valor; marcação protected é removida na saída da thread (ktid
  reusado não herda -12); sweep do dynprio reaplica cap apertado
  também no modo demote-bisect e em workers de overflow
  (registry+128 rastreados); `sched_setattr` do uclamp manual usa
  o nice capado, não a base guest crua. Resíduos honestos: threads
  internas do DXVK criadas a partir de main/present herdam -12 sem
  placement (fora do nosso alcance aqui); se a ladder do main só
  alcançar -4 a sessão desliga mas o main fica em -4 (workers na
  máscara normal, sem cap).
- Regras intactas verificadas no diff: 5 flags de tela preta OFF
  por padrão, cache re2jit-v8 inalterado, `samplerLodBias=0.00`,
  `useEarlyDiscard=False`, VRAM 1800, GPL off,
  ResizeBuffers/resolução/swapchain/`re7.exe` intocados, defaults
  DXVK 3.2.1+FristOneRR e remap R11G11B10 sem regressão, versão
  6.0.4/code 71, workflows intocados.

## F) Lista consolidada de vídeos .mp4 faltantes — FEITO (diagnóstico, local)

- Item 3 do prompt memória/JIT/mf-codec (análise
  `re7-memoria-jit-mfcode-analise-20261218.md`); itens 1 e 2 não
  aplicados (DONTNEED apaga código JIT vivo; memshed já gradual).
  Aprovado pelo dono: "Aplica só a lista de vídeos faltantes, sem
  subir nada".
- `runtime/src/re2_compat.c`: `mf_note_missing_mp4()` chamada só no
  caminho de miss de `mf_try_mp4_override` (antes do log de miss).
  Append de uma linha por hash único em
  `<userdir>/videos_mp4_faltantes.txt` (fora de `videos_mp4/`),
  formato `<hash16>.mp4 size=<bytes do stream>`. Dedup em memória
  por sessão, cap 64 nomes (acima do cap nada mais é anexado);
  entre sessões a linha pode repetir (aceito, diagnóstico).
  Kill-switch `HP_MF_MISSING_LIST=0`. Thread-safety: dedup+append
  serializados por `g_mf_missing_mu` (mutex estático, padrão do
  arquivo — mf pode ser chamado de mais de uma thread guest).
- Não tocado: reprodução/validação ftyp/cap, shim de 16 frames
  pretos, kill-switch `HP_MF_MP4_OVERRIDE`, caminho AMediaCodec.
  Nenhum vídeo convertido nem redistribuído — só a lista, pra ele
  converter os arquivos dele em lote e colocar em
  `user/videos_mp4/<hash16>.mp4`.
- No celular o arquivo aparece em
  `/storage/emulated/0/Android/data/ch.plum.re7recomp/files/user/videos_mp4_faltantes.txt`
  (userdir = `getExternalFilesDir(null)/user`, passado como argv[2]
  ao `SDL_main`; fallback `/sdcard/Android/data/ch.plum.re7recomp/files/user`).
- Teste host (função extraída verbatim, gcc -Wall -Wextra -Werror):
  8 threads × 200 chamadas do mesmo hash = 1 linha; 70 hashes
  distintos = cap de 64 linhas; `HP_MF_MISSING_LIST=0` = nenhum
  arquivo criado. Bloco é `#ifdef __ANDROID__` — compilação
  Android só o CI prova quando o dono mandar subir.
- Regras intactas: 5 flags de tela preta OFF, cache re2jit-v8,
  `samplerLodBias=0.00`, `useEarlyDiscard=False`, VRAM 1800,
  ResizeBuffers/resolução/swapchain/`re7.exe` intocados, nenhuma
  DXVK/driver removido, padrão 3.2.1+FristOneRR mantido, sem bump
  (6.0.4/code 71). Sem push, sem CI.

## G) Spoofing de núcleos + XInput — auditoria, nada a programar

- Botão de núcleos **já existe** no launcher: CPU Cores ciclo
  **Auto → 6 → 4 → 8** (`PREF_CPU_CORES`, exporta `W64_NCPU`).
  Não foi criado botão duplicado.
- Baseline da sessão do log 6.0.3: **Auto = 8 núcleos reportados**
  (no Helio G99 2+6 o Auto nunca reduz); 6 nunca foi testado
  nessa sessão. CPUID folha 1 já reporta 4.
- Ordem de teste (um experimento por vez, mesma cena pesada):
  1º botão de afinidade OFF vs ON reiniciando o jogo;
  2º só depois, CPU Cores **4** com adapt OFF. Se 4 for ambíguo,
  6 é o intermediário. Nunca os dois juntos.
- XInput poll cache: janela temporal **descartada** (hits=1
  misses=343 é por desenho, ~1 poll/frame; ganho teto ~0,003%
  de CPU frente ao gargalo serial de 99%).
- Inconsistências conhecidas (`NUMBER_OF_PROCESSORS=8` hardcoded,
  `GetCurrentProcessorNumber` real) não corrigidas de propósito:
  uma variável por vez; só corrigir se cpu=4 virar adoção.
- Spoof não invalida o cache re2jit-v8 (lido no arranque).
