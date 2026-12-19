# Visual amarelo slim AAA — implementação local (sem push)

Branch local `exp/visual-amarelo-slim`, sobre `exp/integra-fila-0516`
(1.0.15/code 87). **Nada subido, nenhum commit remoto, sem bump de
versão** (bump é na hora do build, por ordem do Eai). Árvore estava
limpa antes; nenhum trabalho de outra tarefa foi revertido.

## O que mudou (só visual/organização/explicações)

- **Acento único amarelo Lanterna Baker** `#F5C518 -> #FFE45C`
  (`COL_AMBER`/`COL_AMBER_LIGHT` em `Launcher.java`, `QM_AMBER` em
  `PadView.java`). Vermelho removido do launcher e do menu rápido
  (gradiente vermelho do PLAY, título vermelho, botão touch
  pressionado vermelho, verde do Done de layout). Neutros viraram
  pretos/grafites quentes; linhas finas, raio 4dp, sem cards pesados.
- **01 Início**: menu lateral fino numerado 01–07 (138dp), arte da
  casa à direita (vídeo/foto existentes, música e animações
  intactos), selo "1 Arquivos > 2 Compilar > 3 Jogar" e botões
  grandes: **1 · SELECIONAR ARQUIVOS DO JOGO** (amarelo cheio,
  pasta do PC) + **PACOTE ZIP** ao lado, **2 · COMPILAR** (outline
  amarelo, alterna esperar compilar — mesmas prefs de antes),
  **3 · INICIAR JOGO** (branco), "Jogar agora" logo abaixo, e
  linhas slim explicadas: perfil/preset, perfil de save, cache
  (.pdata), música (volume/diminuir), GitHub, configurações,
  resumo da configuração ativa, status/progresso/cancelar.
- **02–06 Configurações**: mesma nav numerada (01 volta pra
  inicial), arte à direita (último frame do vídeo fica na tela),
  cada linha com barra amarela, valor em amarelo e **explicação
  curta visível embaixo** — inclusive Dados/Ferramentas e Remover
  driver, que antes não tinham legenda. Botão de arquivos também
  visível em **05 Dados e cache** com o mesmo nome do passo 1.
- **07 Menu rápido**: página no launcher explicando cada item
  (controles reais continuam dentro do jogo, toque longo abre) e,
  no jogo (`PadView`), subtítulo curto em cada item + amarelo
  único + barra amarela nas linhas.
- Strings novas nos **5 idiomas** (501 chaves, paridade e
  formatadores conferidos). "Verificar atualização" **não** foi
  inventado: auto-update segue preparado separado, fora daqui.

## Inventário conferido item a item

42 linhas de configuração, todas com legenda, nenhuma removida:
Gráficos 10 (incl. 14 DXVK sem 2.4.1), Desempenho 13,
Driver/controles 6 (todos os drivers, Qualcomm só importação),
Dados e cache 7, Ferramentas 6 + perfis de save + ajuda +
Redefinir preset/Concluir. Início: arquivos/ZIP, compilar, jogar
agora, iniciar, preset, save, cache, música, GitHub. Menu rápido:
20 linhas explicadas no launcher + subtítulos no jogo (touch, HUD,
.pdata, FPS incl. Livre, salvar cache, exportar log, captura PNG/
recentes, editar/redefinir layout, opacidade/escala, sensibilidade,
vibração, telemetria, CAS, memshed, backup, bateria, sair, voltar).

## Regras RE7 intactas

Nenhuma mudança funcional: mesmos botões/listeners/prefs/padrões.
5 flags tela-preta OFF, cache `re2jit-v8`, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, padrão DXVK 3.2.1 + FristOneRR v4.0.1,
fallback 2.6.9 + faux123 rc17, nada removido, sem tocar
ResizeBuffers/resolução/swapchain/`re7.exe`, sem keystore/
assinatura/auto-update. Diff não toca pref nova (só lê
`PREF_JIT_PRECOMPILE_WAIT` pro toggle do botão 2, mesmo pref).

## Foto real renderizada

`tools/render_amarelo_slim.py` gera as imagens em
`~/workspace/re7-lancamento/previas-layout/foto-real/` lendo as
cores `COL_*` do código, os textos pt-BR reais, o frame do vídeo
da casa do próprio app e as medidas do layout implementado
(sidebar 138dp, pesos 62/30, alturas dos botões), em 2400x1080.
**Bloqueio honesto**: este ambiente não tem JDK/Android SDK/
emulador, então screenshot de emulador e compilação Java não foram
possíveis aqui — o render é fiel ao código, mas a prova final é o
build no CI + teste no celular do Eai (um teste só: abrir, ver
1-2-3, navegar 01–07). Fonte do render (Noto) difere da do Android
(Roboto); glifos ✓/▶/♪ podem variar.

## Validações

- `tools/audit_clean_tree.py`: PASS (313 arquivos).
- `git diff --check`: limpo. XML (manifest + res) parseia; YAML do
  workflow parseia; `sh -n` em todos os `.sh` rastreados: ok.
- Strings: 501 chaves nos 5 idiomas, formatadores idênticos,
  todo `R.string.*` referenciado existe.
- Balanço de chaves/parênteses Java: mesmo delta do HEAD.
- Sem JDK: compilação Java **não** executada (bloqueio acima).
