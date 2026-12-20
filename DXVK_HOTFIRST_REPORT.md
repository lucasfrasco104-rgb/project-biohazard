# DXVK hot-first REAL — 1.0.21-aot.1/code10093 (local, nada subido)

Branch `exp/aot-compilar-tudo`, sobre 2b1f900 (1.0.20-aot.1/code10092).
Programador; revisão de outro agente pendente. Sem push/dispatch.
Eai autorizou mexer no DXVK ("Então mexa ué", 2026-12-20).

## Como o DXVK entra no app (investigação)

- **Não é binário pré-compilado nem fonte vendorizada no git.**
  `tools/fetch_deps.sh` baixa a fonte oficial pinada por commit de
  cada versão para `third_party/` (nunca commitado; neste host o
  `third_party` é symlink pendurado, fonte 3.2.1 não está local).
- `tools/build.sh` roda `gfx/dxvk/prepare_<versao>.py` por backend
  (13 scripts: 321/320/311/310/271/270/262/269/173/172/155/1103/pan;
  2.6.9 é o fork gplall, 1.9.2b é o dxvk-native base). Cada prepare
  copia a fonte para `build/dxvk-<versao>`, aplica patches ancorados
  em texto exato (âncora que move = build falha alto, nunca silencioso)
  e grava `PREPARE_<versao>_SHA256` para re-preparar quando o script
  muda. CMake por backend em `gfx/dxvk/CMakeLists_<versao>.txt`,
  uma `.so` por versão.
- Ou seja: **toda versão é patchável localmente** pelo seu prepare.
  O guard SzInfNan/Qualcomm (passo 15 do prepare_321, idêntico em
  320/311/310) e o remap kfail470 (passo 14) já são prova do padrão.
  Custo de manter patch em 14 versões = 14 âncoras para auditar a
  cada bump upstream; por isso este patch é **só no default 3.2.1**.

## Como a compilação realmente funciona no 3.2.1 (correção do achado anterior)

Verificado na fonte 3.1.1 local (`~/workspace/dxvk311-src`, cujas
âncoras do prepare_321 já foram auditadas 40/40 contra a árvore
3.2.1; o texto de `startWorkers` também bate com o commit upstream
de prioridades):

- **Não existe lista de entradas de state cache para reordenar**
  no 3.x: não há `dxvk_state_cache.cpp`. O que existe é
  `DxvkPipelineWorkers` com **3 buckets FIFO (High/Normal/Low)**.
- `registerShader()` (jogo cria o shader D3D) enfileira a library
  em **Normal**; bind de shader ainda não compilado promove via
  `requestCompileShader()` para **High**; variante otimizada de
  pipeline gráfico vai para **Low**.
- Com `numCompilerThreads=3` (default nosso), a fórmula de tiers
  dá **1 worker capaz de Low/Normal/High + 2 workers só-High**.
  Trabalho Normal em massa compila efetivamente em **1 thread**,
  com 2 workers parados até um bind promover algo para High.
- Com GPL off (nosso conf, regra dura no Mali), o job da library é
  o compile IR dxbc-spirv + layout; a pipeline Vulkan base ainda é
  criada **síncrona no primeiro draw** — nenhum patch de ordem
  remove esse stall; só GPL/async removeria, e GPL está fora.
- Identidade estável por shader existe: `debugName()` = estágio +
  hash do shader, igual entre sessões. Era a peça que faltava.

## O que foi implementado (menor patch real, só 3.2.1)

`gfx/dxvk/prepare_321.py` **passo 16**, atrás de env
`HP_DXVK_HOTFIRST=1` exato (qualquer outro valor = scheduling
upstream idêntico, nenhum arquivo lido/escrito):

1. **Grava uso**: em `requestCompileShader()` (primeiro bind que
   precisa compilar, no máximo 1x por shader por sessão), anexa o
   `debugName()` em `$DXVK_STATE_CACHE_PATH/hp_hotfirst.txt`
   (= `dxvk321_cache/hp_hotfirst.txt`, append-only, fecha por
   registro, sobrevive a kill, teto 16384, dedupe na leitura).
2. **Compila hot primeiro na abertura seguinte**: em
   `registerShader()`, shader gravado entre os primeiros 1024
   binds entra em **High** (os 3 workers), gravado depois entra em
   **Normal**, nunca bindado entra em **Low** (não compete com o
   que a sessão anterior realmente usou).
3. Host (`android_main.c`): `setenv HP_DXVK_HOTFIRST=1` com
   overwrite=0 **só quando o backend efetivo é 3.2.1**, nesta
   árvore AOT; `HP_DXVK_HOTFIRST=0` explícito sempre vence
   (kill-switch). Log `[dxvk] hot-first=...` + logs do DXVK
   `DXVK-321 hot-first: enabled, N recorded...` / `recorded...`.
4. Bump **1.0.21-aot.1/code10093** (10090–10092 não reusados).

Limites honestos: dentro do bucket High a ordem é a de criação dos
shaders, não o rank fino (ordenar o bucket = passo 2 se o log
mostrar >1024 shaders quentes disputando); primeira sessão só
grava (ganho, se houver, é da 2ª abertura em diante); sinal é
ordem de primeiro bind, não draw_count (contar draws mexeria no
hot path de bind/draw — recusado nesta versão); stall síncrono de
pipeline base no primeiro draw continua; **nenhuma promessa de
FPS** — o ganho esperado é menos espera/stutter de compilação IR
nos primeiros minutos e workers parados trabalhando no que importa.
O `hp_hotfirst.txt` entra no inventário/backup do ShaderWarmup
como qualquer arquivo do cache (pequeno); apagar o arquivo só
reseta o ranking, formato de cache nenhum muda.

## Riscos

- Âncoras validadas contra a fonte 3.1.1 local (3/3, contagem 1);
  contra a 3.2.1 real só o CI prova — se uma âncora moveu, o
  prepare **falha alto no CI** e nenhum APK quebrado sai. É o
  risco principal e é fail-safe.
- Compatibilidade Mali/PanVK: patch não toca Vulkan, formato,
  GPL, sampler nem swapchain; só muda bucket de fila e escreve um
  txt no dir de cache já nosso. Deadlock: lock próprio nunca é
  segurado junto dos locks do pipeline manager/workers (record e
  priority soltam antes de qualquer chamada DXVK).
- CPU/térmica: High usa os 3 workers que já existem (teto
  `numCompilerThreads=3` inalterado); trabalho total é o mesmo,
  só a ordem muda. Threads já rodam em prioridade Lowest upstream.
- Adreno/Turnip: mesmo caminho 3.2.1, sem gate de vendor; se um
  dia portar para a principal, vale para os dois — decisão do Eai.
- Manutenção: 1 prepare só; os outros 13 backends intocados,
  nenhum removido. Fallback 2.6.9+faux123 idêntico.

## Validações (locais, sem JDK/NDK/fonte 3.2.1 neste host)

- Âncoras do passo 16 extraídas por AST do prepare_321 e aplicadas
  à fonte 3.1.1 local: 3/3 com contagem exata 1.
- Helper C++ extraído do patch, compilado isolado com stubs
  (`g++ -std=c++17 -Wall -Wextra`): grava ordem, dedupe, persiste
  entre execuções, gravado=High(0), desconhecido=Low(2),
  gate off=Normal(1) sem tocar arquivo. PASS.
- `python3 -m py_compile gfx/dxvk/prepare_321.py` OK.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver
  commit. Sem string nova (paridade x5 intocada, 544 chaves).
- **Não provado localmente**: compilação do DXVK 3.2.1 patchado e
  comportamento no aparelho — prova é CI + teste do Eai, como
  sempre. Nada foi disparado (run 50571665128 intocado).

## Regras duras

Diff não toca: 5 flags OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`,
`HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8`,
`samplerLodBias=0.00`, `useEarlyDiscard=False`, GPL off no Mali
(`gplAsyncCache=False`, `minSwapchainLatency=False`), padrão
3.2.1+FristOneRR / fallback 2.6.9+rc17, ResizeBuffers/resolução/
swapchain/`re7.exe`, chave AOT separada, updater só `-aot-`.
Nenhum DXVK/driver removido.

## Próximo passo para o Eai decidir

1. Revisão do outro agente (regra dos dois agentes) e, quando ele
   mandar "sobe", CI prova as âncoras na 3.2.1 real.
2. Teste no aparelho em 2 aberturas: 1ª grava (log `recorded`),
   2ª deve mostrar `enabled, N recorded` e é nela que se compara
   stutter/tempo até gameplay. Kill-switch `HP_DXVK_HOTFIRST=0`
   para A/B sem trocar de build.
3. Se o log mostrar total >>1024 ou ganho nulo, decidir: rank fino
   dentro do High, limiar maior, ou desligar e manter só metadados.
4. Portar para a principal (e/ou outros backends) só com ordem
   explícita dele.

## Revisão (segundo agente, 2026-12-20) — APROVADO COM RESSALVAS + 1 correção

Correção bloqueante aplicada em commit local separado
(1.0.22-aot.1/code10094): **shader não gravado NÃO cai mais para
Low; fica Normal (upstream)**. Motivo provado na fonte 3.1.1:
`BindShader` só chama `requestCompileShader` enquanto
`needsCompile()` é true, e `notifyCompile()` dispara quando o
worker começa a compilar a library. Ou seja, o sinal gravado é
"bind antes da compilação começar" (compile-miss), não "primeiro
bind": shader que terminou de compilar antes do primeiro bind
nunca é gravado, e compute shader também nunca (o caminho de
bind de CS não chama `requestCompileShader`). Rebaixar não
gravados para Low puniria shader quente já compilado + todos os
CS, e tornaria a 1ª sessão (a que grava, rank vazio) toda Low —
ordenação pior que upstream (library competindo FIFO com as
variantes otimizadas, também Low). Com a correção, só os 1024
primeiros gravados diferem do upstream (High, 3 workers
preferem High); primeira sessão = upstream + gravação.

Ressalvas que ficam (não bloqueantes, decidir com log do teste):
- Hot-first parcial: dentro do High a ordem é criação, não rank;
  High com 1024 pode atrasar um shader de rank baixo criado
  tarde (promoção no bind não fura fila High existente, só
  duplica job — `compilePipelineLibrary` não deduplica).
- Rank append-only congela os 1024 primeiros para sempre; sem
  envelhecimento, área nova nunca entra no High e, no teto de
  16384, shader novo nunca grava (agora sem punição: fica Normal).
- Gravação faz fopen/fwrite/fclose sob o lock próprio na thread
  que deu bind com miss (1x por shader); custo pequeno frente ao
  stall de compilação, mas existe. Gate off também deixa
  lock+hash por register/request (scheduling idêntico, custo ~0).
- Stall síncrono da pipeline base no 1º draw continua (GPL off);
  ganho possível é só espera de IR nos primeiros minutos, sem
  promessa de FPS. High concentra CPU nos 3 workers Lowest já
  existentes: trabalho total igual, pico térmico/concorrência
  com JIT/loading no G99 é o que o teste precisa observar.
- Âncoras 3/3 reproduzidas na 3.1.1 local; na 3.2.1 real só o
  CI prova (prepare falha alto). Sem JDK/NDK local: compilação
  do DXVK patchado não provada aqui.
