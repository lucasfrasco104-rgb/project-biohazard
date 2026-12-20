# Catálogo mestre hot-first + perfil menu/gameplay — 1.0.23-aot.1/code10095 (local, nada subido)

Branch `exp/aot-compilar-tudo`, sobre ec38716 (1.0.22-aot.1/code10094).
Programador; revisão de outro agente pendente. Sem push/dispatch.
Eai autorizou ("Faça", 2026-12-20): (1) catálogo mestre
embutido/atualizável, (2) perfil menu vs gameplay se viável de verdade.

## Resumo honesto

1. **Catálogo mestre: mecanismo completo, conteúdo placeholder.**
   Ainda não existe catálogo real gravado, então o asset embutido é
   v0 com **zero entradas e efeito zero**, marcado como placeholder.
   O mecanismo inteiro (instalar, validar, atualizar sem APK, merge
   com prioridade local, fallback seguro) está implementado e testado
   no host. Quando o Eai gravar um `hp_hotfirst.txt` jogando, gerar o
   catálogo real é um comando (abaixo).
2. **Menu vs gameplay: não existe sinal confiável no código atual**
   (evidência abaixo). Não inventei detecção. O que entrou de verdade:
   fase `g`/`m` **curada na geração do catálogo** (onde a fase é
   conhecida pela sessão gravada) com gameplay recebendo os slots High
   primeiro, e **tempo de gravação como metadado** no arquivo local
   para permitir essa curadoria. Pausar compilação em cena pesada e
   rebaixar shader "de menu" por tempo de boot foram recusados com
   motivo documentado. **Nenhuma promessa de FPS.**

## 1) Catálogo mestre — o que entrou

Formato (`hp_hotfirst_master.txt`, texto puro, só hashes/ordem):

```
# hp-hotfirst-master v1
# catalog_version: 1
# dxvk: 3.2.1
# entries: 1234
# sha256: <sha256 das linhas de entrada>
fs.<32 hex> g      <- gameplay
vs.<32 hex>        <- sem fase
fs.<32 hex> m      <- menu/cedo
```

Nome do shader = `debugName()` do DXVK = estágio + `.` + 32 hex
(verificado em `dxvk_shader_key.cpp` da fonte 3.1.1 local). Nenhum
dado pessoal cabe no formato: a validação rejeita qualquer linha que
não seja exatamente esse padrão (+ fase opcional).

Fontes e instalação (`HotFirstCatalog.java`, thread de fundo do
launcher junto do passe de shader-warmup, nunca bloqueia o PLAY):

- **Asset embutido** `assets/hp_hotfirst_master.txt` (hoje placeholder v0).
- **Atualizável sem APK**: arquivo `user/hp_hotfirst_master_update.txt`
  largado pelo usuário (pasta visível via USB).
- Vence o maior `catalog_version` (update ganha empate); **nunca
  rebaixa** um catálogo instalado mais novo; mesmo número com conteúdo
  diferente só substitui vindo do arquivo de update (ato explícito) —
  catálogo novo de verdade tem que subir o número.
- Instalação atômica (tmp+rename+sync) em
  `user/dxvk321_cache/hp_hotfirst_master.txt`, **ao lado** do arquivo
  local, nunca mesclado dentro dele.
- Validação estrita no launcher: magic, `catalog_version`, contagem,
  SHA-256 das entradas, formato de cada entrada, sem duplicados,
  tetos (1 MiB, 16384 entradas), `dxvk: 3.2.1`. Candidato inválido é
  ignorado com log; instalado corrompido é substituído por candidato
  válido (ou removido se não houver). Pior caso = comportamento
  anterior (só arquivo local). O DXVK reconfere a estrutura (magic,
  tetos, fase, duplicados) e ignora o catálogo inteiro se algo estiver
  errado — defesa em profundidade, fallback local sempre.
- Se o PLAY ganhar a corrida da thread na primeira abertura, o
  catálogo vale da abertura seguinte. Arquivo é pequeno; na prática
  instala antes. Limpar cache no launcher apaga o instalado junto do
  resto do `dxvk321_cache`; o próximo passe reinstala (o arquivo de
  update em `user/` sobrevive e volta a valer).
- Kill-switch existente continua valendo para os dois arquivos:
  `HP_DXVK_HOTFIRST=0` = scheduling upstream exato, nenhum arquivo
  lido/escrito pelo DXVK. A instalação do catálogo segue o toggle de
  shader-warmup do launcher (mesma thread); com o toggle desligado
  nada novo instala, mas um catálogo já instalado continua sendo lido
  pelo DXVK enquanto o hot-first estiver ligado — semântica atual do
  toggle, registrada aqui para não surpreender.

Merge/prioridade (`gfx/dxvk/prepare_321.py` passo 17, estende o
helper do passo 16 nas **mesmas 3 âncoras**, nenhuma âncora nova):

- Os 1024 slots High são do **arquivo local primeiro** (ranks 0–1023).
  Entradas do mestre que não estão no local só preenchem os slots que
  sobram, na ordem de fase: **`g` (gameplay) → sem fase → `m` (menu)**,
  ordem do arquivo dentro de cada fase.
- Usuário novo (sem local): os 1024 primeiros do catálogo nessa ordem
  de fase compilam em High já na primeira abertura — é o objetivo.
- Usuário estabelecido (local ≥1024): mestre concede **0 slots** e
  nada muda para ele. Progresso local nunca é apagado, reordenado ou
  punido por atualização de catálogo; apagar o
  `hp_hotfirst_master.txt` instalado reverte por completo.
- Shader do mestre que der compile-miss é gravado no arquivo local
  normalmente (vira local). Não-gravado continua **Normal, nunca Low**
  (correção do revisor na 1.0.22, mantida).
- Log novo: `DXVK-321 hot-first: master catalog vN, X entries, Y
  granted High slot(s) after local priority (local=Z)` +
  `[hotfirst-catalog] installed vN entries=X from ...` no launcher.
  É assim que se prova no aparelho o que aconteceu.

## 2) Menu vs gameplay — viabilidade com evidência

**Não há sinal confiável de "está no menu" vs "está em gameplay" no
código atual.** Isto já estava documentado e provado no próprio repo:

- `runtime/src/hp_wave3.h` (item 6, contenção menu/cutscene): "There
  is NO reliable 'in menu' signal: presents flow in menus and gameplay
  alike, and stalled presents mean loading". Os sinais reais são:
  contador de presents, flag de pausa e atividade de vídeo MF
  (cutscene). MF prova cutscene, não menu nem gameplay.
- A heurística existente de presents (`HP_DYNP_MIN_PRESENTS=1800` no
  wave2) é um piso grosseiro de "ainda é boot/menu/loading" para não
  rebaixar thread durante o carregamento — não separa menu de
  gameplay: ficar 2 min no menu passa de 1800 presents, e carregar
  save rápido entra em gameplay antes disso.
- Tempo desde o boot é ainda mais fraco pelo mesmo motivo (tempo de
  menu varia por pessoa/sessão). Rebaixar shader gravado cedo puniria
  gameplay real de quem carrega rápido, e promoveria shader de menu
  de quem demora no menu. **Recusado como regra de prioridade.**
- Pausar compilação em segundo plano em cena pesada: também não
  viável agora. `DxvkPipelineWorkers` não expõe pausa (só
  `stopWorkers()`, que descarta a fila — verificado no header 3.1.1);
  não existe canal host→DXVK em runtime (env é lido antes do dlopen,
  nenhum símbolo de controle exportado; o host tem fps mediano/
  presents, o DXVK não recebe isso); e segurar compilação troca
  stutter de agora por compile-miss pior depois — a lição do wave2
  (rebaixar worker derrubou fps de 20 para 5.6–8.1 no log do
  aparelho). Workers já rodam em prioridade Lowest com
  `numCompilerThreads` limitado pelo host e toggle térmico existente.

**O que entrou de verdade (parte viável e honesta):**

1. **Fase curada no catálogo** (`g`/`m`): quem gera o catálogo sabe
   onde a sessão estava (limiar de tempo escolhido da sessão real, ou
   duas gravações menu/gameplay). O DXVK concede os slots do mestre
   gameplay-primeiro: durante o menu do usuário novo, os 3 workers
   compilam shader de gameplay em High em vez de gastar o orçamento
   com logo/menu. Trade-off registrado: com orçamento apertado,
   shader só-de-menu fica Normal (1 worker) na primeira abertura —
   mas bind com miss ainda promove para High pelo caminho upstream, e
   se o catálogo total couber em 1024, tudo é High de qualquer forma.
2. **Metadado de tempo na gravação local**: linha nova é
   `<nome> <segundos_desde_o_load>` (load ≈ criação do device, antes
   dos logos; teto 86400). Formato antigo (só nome) continua lido.
   O tempo **não muda prioridade nenhuma** — serve para curar o
   catálogo (separar g/m) e para diagnóstico futuro com log real na
   mão, em vez de chute.

Design futuro, se um dia valer (projeto próprio, com A/B no aparelho):
símbolo fraco exportado no patch do DXVK (`hp_dxvk_set_compile_pause`)
alimentado a cada 2 s pelo `cache_save_thread` com fps mediano +
presents + histerese + orçamento máximo de pausa anti-inanição. Sem
sinal de menu, isso seria "pausar em fps sustentado baixo", não
"pausar em gameplay" — e o risco de piorar o compile-miss precisa de
medição antes de qualquer padrão ligado.

## Como gerar o catálogo real (quando o Eai gravar)

1. Jogar com o hot-first ligado (padrão nesta árvore): boot → menu →
   gameplay de verdade, idealmente mais de uma área. A ordem acumula
   em `Android/data/ch.plum.re7recomp.aot/files/user/dxvk321_cache/hp_hotfirst.txt`.
2. Copiar esse arquivo para cá e rodar (limiar = quando o gameplay
   realmente começou naquela sessão; ajustar):
   `python3 tools/make_hotfirst_master.py --catalog-version 1 --gameplay-after-seconds 180 --out hp_hotfirst_master.txt hp_hotfirst.txt`
   Alternativa em duas sessões: `--menu-file A --gameplay-file B`
   (entradas de A = `m`, pois já apareciam no menu; entradas de B
   que não estão em A = `g`, pois só apareceram depois do menu —
   a sessão que chega ao gameplay também passou pelo boot/menu,
   então entrada presente nas duas é menu/cedo, não gameplay).
   Correção local de 2026-12-20: a semântica anterior era invertida
   na prática (tudo de B virava `g`, só o exclusivo de A virava
   `m`); corrigida em `tools/make_hotfirst_master.py` + teste
   `test_two_session_split`, **ainda não subiu** (sem commit/push).
   Ordem emitida: bloco `g` primeiro, depois `m`, ordem de gravação
   preservada dentro de cada fase — compatível com o consumo
   (HotFirstCatalog só valida/instala; o DXVK preenche os slots
   High por balde de fase g → sem fase → m, usando a ordem do
   arquivo só dentro da fase) e o corte no teto de entradas
   descarta a cauda `m`, nunca gameplay.
   O gerador sanitiza (descarta e conta qualquer linha que não seja
   hash de shader — caminho/nome/texto livre nunca passa), deduplica
   mantendo a primeira ocorrência, recusa versão 0 e catálogo vazio,
   e autovalida o que emite com a mesma regra do launcher.
   `--check arquivo` valida um catálogo existente.
3. Entregar de um dos dois jeitos: substituir o asset
   `android/app/src/main/assets/hp_hotfirst_master.txt` (subir
   `catalog_version` a cada catálogo novo) **ou** mandar o arquivo
   para largar como `user/hp_hotfirst_master_update.txt` no aparelho.

## Limites honestos / ressalvas

- **Placeholder = efeito zero até existir catálogo real.** Esta build
  prova o mecanismo, não melhora abertura de ninguém ainda.
- O catálogo herda o ponto cego do sinal: shader que compilou antes
  do primeiro bind e compute shader nunca gravam (revisão da 1.0.22),
  logo não entram no mapa. Eles ficam Normal, como hoje.
- Dentro do bucket High a ordem continua sendo ordem de criação do
  shader, não rank fino (limite já registrado na 1.0.21).
- Stall síncrono da pipeline base no primeiro draw continua (GPL off
  no Mali, regra dura). Ganho possível, quando houver catálogo, é só
  menos espera de compilação IR nos primeiros minutos do usuário
  novo. Sem promessa de FPS, sem promessa de menos stutter.
- Âncoras do prepare: as mesmas 3 do passo 16, contagem exata 1 na
  fonte 3.1.1 local; na 3.2.1 real só o CI prova (prepare falha alto
  se uma âncora moveu). Sem JDK neste host: `HotFirstCatalog.java` e
  `TestHotFirstCatalog.java` **não foram compilados aqui** — a lógica
  espelha a do gerador Python testado, mas compilação Java é prova do
  CI/revisor, não afirmada.
- Catálogo é específico do DXVK 3.2.1 (hashes/ordem desse backend);
  outros 13 backends intocados, fallback 2.6.9+faux123 idêntico.

## Validações locais

- `tools/test_make_hotfirst_master.py`: 8 testes OK (sanitização sem
  dado pessoal, dedupe, roundtrip g/m, placeholder válido, corrupção
  rejeitada, split por limiar, split duas sessões, versão 0 recusada).
- `tools/test_hotfirst_catalog.py`: 7 testes OK — extrai o helper C++
  exato do prepare_321 (AST), compila isolado (`g++ -std=c++17 -Wall
  -Wextra`) e prova: usuário novo gameplay-primeiro com orçamento
  1024, prioridade local absoluta (1000 local → 24 slots), local cheio
  → 0 slots e nada em Low, mestre corrompido ignorado com local
  intacto, placeholder sem efeito, gate off não toca arquivo, formato
  de gravação com elapsed relido na abertura seguinte.
- `--check` no asset placeholder: `OK catalog_version=0 entries=0`.
- Âncoras 3/3 contagem 1 na fonte 3.1.1; helper extraído idêntico ao
  texto inserido. `py_compile` OK nos 4 arquivos Python.
- Strings x5: 544 chaves idênticas (nenhuma string nova).
- `git diff --check` OK. Audit: ver commit.
- Grep do diff pelas regras duras: nenhuma linha tocada.

## Regras duras

Diff não toca: 5 flags OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`,
`HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8`,
`samplerLodBias=0.00`, `useEarlyDiscard=False`, GPL off no Mali,
ResizeBuffers/resolução/swapchain/`re7.exe`, padrão 3.2.1+FristOneRR /
fallback 2.6.9+rc17, outros 13 DXVK, chave fixa AOT separada, updater
só `-aot-`, 42 configs, visual amarelo slim/só música. Nenhum
DXVK/driver removido. Bump único **1.0.23-aot.1/code10095**
(10090–10094 não reusados).

## Teste pro Eai quando der "sobe" (um só, essencial)

1. Instalar a 1.0.23-aot.1 e abrir o jogo uma vez. No log devem
   aparecer `[hotfirst-catalog] installed v0 entries=0` e
   `DXVK-321 hot-first: master catalog v0, 0 entries, 0 granted` —
   prova o mecanismo sem mudar comportamento (placeholder).
2. Para provar catálogo de verdade sem perder a gravação dele:
   gerar o catálogo v1 do `hp_hotfirst.txt` atual dele (comando
   acima), largar como `user/hp_hotfirst_master_update.txt`,
   renomear o `dxvk321_cache/hp_hotfirst.txt` para `.bak` (simula
   usuário novo), abrir: log deve mostrar `installed v1` e
   `granted High` > 0. Depois apagar o update + o instalado e
   devolver o `.bak` ao nome original. Comparar tempo até gameplay/
   stutter inicial com e sem, mesma área; `HP_DXVK_HOTFIRST=0` é o
   A/B sem trocar de build.
