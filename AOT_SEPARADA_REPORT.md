# Build separada AOT / compilar tudo antes — preparada local, nada subiu

Base: `7306df0` (principal `exp/visual-amarelo-slim`, 1.0.18/code 90).
Branch isolada: `exp/aot-compilar-tudo`, worktree `~/workspace/re7-aot-separada`.
**Nada foi subido, nenhum push, nenhum CI disparado.** A worktree principal
não foi tocada. Sem JDK/Android SDK nesta máquina: o Java **não compilou
aqui** — a prova de build continua sendo CI + celular, depois do "sobe" do
Eai e da revisão do segundo agente.

## O que é a variante (e o que ela não é)

É o **mesmo app e o mesmo motor** da principal, instalando **ao lado** dela,
com uma única diferença de comportamento: na primeira abertura, "compilar
tudo" (sweep completo da `.pdata`, `PREF_JIT_PRECOMPILE_ALL`) e "esperar
compilar" (`PREF_JIT_PRECOMPILE_WAIT`) já vêm **ligados**. Ou seja: a
primeira entrada no jogo espera a pré-compilação completa no próprio
celular (com o boost de até 6 workers que já existe no modo esperar) e só
depois libera; nas entradas seguintes, com o cache completo, o gate de
cobertura existente libera rápido sem recompilar nada.

Nome honesto: isto é **pré-compilação completa on-device**, não o bundle
AOT de host (`assets/aot`). O código gerado é o mesmo cache `re2jit-v8` de
sempre, só que preenchido inteiro antes de jogar em vez de sob demanda
durante o jogo. O ganho esperado é **não ter compilação no meio do jogo**
para as funções cobertas pela `.pdata` (270.706 entradas); FPS de regime,
depois de compilado, tende a ser o mesmo da principal — quem decide é o
teste no celular, não este relatório. Funções fora da `.pdata` continuam
caindo no Lazy JIT sob demanda, como hoje.

## Diff resumido, arquivo a arquivo (8 arquivos + este relatório)

- `android/app/build.gradle.kts`
  - `applicationIdSuffix = ".aot"` → pacote `ch.plum.re7recomp.aot`,
    instala ao lado da principal sem sobrescrever nada dela.
  - `versionName = "1.0.18-aot.1"`, `versionCode = 10090`
    (= 10000 + 90, o code da base). Justificativa: pacote separado tem
    linha de código própria, mas o Eai distingue build pelo número;
    10090 nunca colide nem se confunde com a linha principal (88/89/90
    já usados lá, 91+ serão dela). Próxima build AOT incrementa a partir
    de 10090, sem reuso.
  - `buildConfigField AOT_VARIANT = true`: trava a semeadura de defaults
    nesta variante. O campo é obrigatório: o `Launcher` referencia
    `BuildConfig.AOT_VARIANT`, então portar o código pra principal sem
    o campo **quebra a compilação** (fail-safe), não mantém defaults em
    silêncio — na principal ele teria de ser `false`, explícito.
- `android/app/src/main/java/ch/plum/re7recomp/Launcher.java`
  - No `onCreate`, se `BuildConfig.AOT_VARIANT` e a pref **nunca foi
    gravada**, semeia `jit_precompile_all=true` e
    `jit_precompile_wait=true`, uma única vez.
  - **Escolha salva sempre vence**: "Jogar agora", o botão 2·COMPILAR e
    os toggles de Configurações gravam nas mesmas prefs; desligar uma
    vez fica desligado nos próximos boots, nunca é forçado de volta.
    Limpar os dados do app AOT volta ao padrão ligado (é uma instalação
    nova, comportamento esperado).
  - Comentários das duas prefs atualizados. Nenhuma outra lógica muda:
    sweep, hold `precompile_wait.hold`, boost de workers, gate de cache
    completo, cancelar/entrar antes — tudo é o caminho já existente.
- `android/app/src/main/res/values*/strings.xml` (5 idiomas)
  - Só `app_name`: "Biohazard 7" → **"Biohazard 7 AOT"** nos cinco
    locales (nome próprio, igual em todos; nenhuma chave nova, paridade
    mantida — ver validações). O subtítulo continua o do Lazy JIT de
    propósito: chamar de "ARM64 AOT + fallback" seria mentira, não há
    bundle AOT neste APK. O ícone é o mesmo; quem distingue é o nome.

- `android/app/src/main/java/ch/plum/re7recomp/AutoBackup.java`
  (correção da revisão)
  - O `backup-info.txt` tinha o caminho de restore hardcoded
    `Android/media/ch.plum.re7recomp/saves` — na variante `.aot` isso
    apontava pra pasta da principal e podia fazer o usuário copiar
    saves por cima do app errado. Agora o texto usa
    `saveDir.getAbsolutePath()` (a pasta real deste pacote, via
    `getExternalMediaDirs()`), correto nas duas linhas e também no
    fallback `steam_saves`. O arquivo é texto hardcoded em inglês
    (não é string localizada), padrão mantido, só o caminho mudou.
    Observado e **não** tocado (fora do escopo): `Launcher.java:6044`
    tem fallback de exibição `Android/obb/ch.plum.re7recomp` hardcoded
    quando `obb` é null — mesma classe de problema, fica pra decisão
    separada.

Nada no caminho de renderização foi tocado. Regras duras intactas: 5 flags
de tela preta OFF, cache `re2jit-v8` inalterado, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, padrão DXVK 3.2.1 + FristOneRR com fallback
2.6.9 + faux123 rc17, nenhum DXVK/driver removido, sem tocar
ResizeBuffers/resolução/swapchain/`re7.exe`, TSO fora, frame generation
fora, zero arquivos do jogo, sem link de download do jogo.

## Viabilidade: on-device (este caminho) vs AOT de host

**On-device é o caminho**, por três motivos concretos:

1. **Clean-room/CI**: o AOT de host (`tools/build.sh --aot <re7.exe>`,
   `jit aot_compile` → `assets/aot`) exige o `re7.exe` do usuário e
   embute código derivado do jogo dentro do APK. Isso não pode ir pra
   CI nem pra repo público, e aqui não há o exe (nem vai ser procurado/
   baixado). Um AOT de host pessoal, gerado localmente com o exe dele,
   é teoricamente possível, mas geraria um APK não distribuível, preso
   àquela versão exata do exe, e ainda precisaria desta mesma identidade
   separada pra comparar — sem medir nada antes, porque sem o exe não
   dá pra gerar nem medir.
2. **Reusa o que já está provado**: sweep `.pdata` completo, cache v8,
   gate de cobertura, hold de espera, boost de 6 workers, entrar-antes/
   cancelar, retomada após kill. O diff inteiro é identidade + defaults.
3. **Comparável de verdade**: mesmo binário/motor da principal, só muda
   quando compila. É a comparação que o Eai pediu.

Limite honesto: pré-compilar tudo não muda o teto de FPS em área pesada
(CPU/tradução, como medido na 6.0.4); muda **quando** o custo de compilar
é pago. Se a principal já está com o cache completo, a diferença prática
pode ser pequena — a comparação só é justa com a cauda faltando ou cache
frio na variante.

## Tempo de compilação: medido vs estimado (separados)

Fonte: `COMPILAR_ANTES_REPORT.md` (logs do celular do Eai, 2026-12-16).

**Medido** (2 workers nos núcleos little, full duty contínuo, janela
t=0–15 s, cache parcial): 311 queue/s, 235 published/s.

| Cenário | Tempo | Natureza |
|---|---|---|
| Cache já completo | gate ~1,7 s, **zero workers**; boot `jit_init` ~1,1–1,5 s | medido em log |
| Cauda de ~99 mil entradas faltando | ~5,3 min full duty (99.000 ÷ 311/s) | conta sobre taxa medida |
| Cache frio, 270.706 entradas | ~14,5 min full duty (270.706 ÷ 311/s) | conta sobre taxa medida |

**Estimado** (boost de até 6 workers, todos os núcleos, nice +5 — código
pronto, **nunca medido no celular**): a hipótese registrada no relatório
anterior é 1,8–2,5× sobre a taxa de 2 workers (publish sob lock,
checkpoint serializado e térmica limitam; escala perfeita de 3× não
acontece). Aplicando: frio ~14,5 min → **~5,8–8,1 min**; cauda de 99 mil
→ **~2,1–2,9 min**. É estimativa rotulada, não promessa — o primeiro log
de uma sessão "esperar" com cauda faltando decide.

Correção explícita: a afirmação anterior de que "pode passar de uma hora"
**não tem evidência** e está errada pelos números acima. Mesmo no regime
fraco de half duty durante gameplay (~140–190 published/s medidos), o
cache frio inteiro daria ~24–32 min — e o modo esperar nem usa half duty,
é full duty atrás do overlay por desenho. O teto realista é ~15–19 min
sem boost, provavelmente menos com boost.

Ressalva do teto frio (revisão): os ~14,5 min acima usam a taxa de fila
(311 queue/s); pela taxa publicada (235 published/s, que é o que vira
cache de verdade), o frio inteiro dá 270.706 ÷ 235 ≈ **~19 min**. E as
duas taxas vêm de uma janela medida curta (t=0–15 s, cache parcial):
numa compilação contínua de ~15–19 min, throttle térmico pode derrubar
a taxa no meio do caminho — é **hipótese**, não medição; ninguém mediu
a taxa sustentada por minutos. Então o honesto é: teto frio sem boost
**~15–19 min** pelas taxas de 15 s, podendo passar disso se esquentar.
O primeiro log de uma sessão fria de verdade decide.

Ressalva do primeiro boot: se o APK do CI trouxer o cache embutido
(`assets/re7_mali_cache.zip`, como na principal), a variante pode já
nascer com o cache completo ou quase — aí a primeira espera é só a cauda
que faltar, podendo ser segundos. Isso é bom pro uso, mas pra **comparar**
compilação fria seria preciso a cauda existir de verdade; não se apaga
cache pronto pra forçar teste.

## Custos e riscos

- **Dados totalmente separados** (pacote diferente): benefício — a
  principal fica intocada, desinstalar a variante não afeta nada dela;
  custo — a variante nasce vazia. É preciso importar os arquivos do jogo
  de novo nela (~15 GB, o passo mais caro) ou copiar manualmente a pasta
  `game` para `Android/data/ch.plum.re7recomp.aot/files/game` (mesmo
  layout que o código já espera; cópia manual **não testada**, não é uma
  migração do app). Saves: copiar para
  `Android/media/ch.plum.re7recomp.aot/saves`. Cache JIT: copiar para
  `Android/data/ch.plum.re7recomp.aot/files/user/jit_cache` — mas copiar
  o cache completo anula justamente a compilação que se quer comparar;
  pra comparar, o certo é deixar compilar (ou importar só o embutido).
  Nenhuma migração automática foi inventada.
- **Configurações zeradas** na variante (preset, resolução, DXVK, driver
  voltam aos padrões): pra comparação justa, igualar manualmente com a
  principal antes de medir.
- **Espaço duplicado**: jogo (~15 GB) + cache JIT (centenas de MB) +
  caches DXVK/Mesa próprios. O cache de pipeline DXVK também nasce frio:
  a primeira sessão pode ter engasgo de shader que não é culpa da
  variante — comparar a partir da segunda entrada, ou aceitar o ruído.
- **Calor/bateria na primeira compilação**: até 6 workers full duty por
  minutos esquentam o G99; se entrar no jogo logo em seguida, pode
  começar já quente/throttled e contaminar a comparação de FPS. Deixar
  o celular descansar entre compilar e medir. Dá pra entrar antes a
  qualquer momento ("Jogar agora"/cancelar continuam funcionais) e o
  sweep retoma depois.
- **Dois ícones iguais** na gaveta, só o nome muda ("Biohazard 7 AOT").
- Risco de código: baixo e reversível (identidade + semeadura de pref).
  O risco real é o de sempre: Java não compilou localmente; erro de
  sintaxe/BuildConfig só aparece no CI. Nenhum caminho nativo novo.
- **Guarda futura no auto-update**: se o auto-update (preparado local,
  ainda não integrado) um dia entrar nas duas linhas, ele precisa de
  guarda por variante (`BuildConfig.AOT_VARIANT` / pacote): a variante
  `.aot` nunca pode baixar/instalar o APK da linha principal nem o
  contrário — pacote diferente nem instala por cima, mas oferecer o
  download errado confunde e pode fazer o usuário trocar de app sem
  perceber. Cada linha só se atualiza pelo seu próprio canal/release.

## Validações rodadas localmente

- `python3 tools/audit_clean_tree.py` → **AUDIT PASS (324 files clean)**.
- `git diff --check` → limpo.
- Paridade de strings nos 5 locales (script XML): 510 chaves em cada um,
  zero faltando/extras, zero divergência de formatadores; `app_name`
  = "Biohazard 7 AOT" nos cinco.
- Não rodado: compilação Java/Gradle (sem JDK/Android SDK aqui) e
  `cargo test` do jit (nenhum código Rust mudou; pesado sem necessidade).
  Prova final = CI verde + celular.

## Teste único essencial no celular (quando/se subir)

Instalar ao lado da principal e confirmar: os dois ícones coexistem
("Biohazard 7" e "Biohazard 7 AOT"); abrir a AOT, importar/copiar os
arquivos, igualar preset/DXVK/driver com a principal; na primeira
entrada, o 2·COMPILAR já vem marcado, a espera acontece com progresso e
libera sozinha no fim (ou entra antes pelo "Jogar agora"); imagem do jogo
aparece; fechar e abrir de novo entra rápido sem recompilar; desligar o
esperar uma vez e confirmar que continua desligado no boot seguinte.
Enviar o log dessa primeira sessão — é ele que mede o boost de verdade
(linhas `jitPrecompileAll/Wait=true`, `[jit-pre] wait boost ...`,
`queue_done`/s nos `progress`, ou `all_complete_cache_present` se o cache
já nasceu completo).
