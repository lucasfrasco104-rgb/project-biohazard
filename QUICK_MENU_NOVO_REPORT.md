# Quick Menu novo (Steam Deck) — relatório

Implementado sobre a 0.5.22-exp/code 63 local (sem bump, sem push, sem CI).
Overlay dentro do PadView/Re7Activity: nenhuma Activity nova, SurfaceView
nunca redimensionada/pausada. ResizeBuffers/swapchain/resolução/re7.exe,
samplerLodBias=0.00, useEarlyDiscard=False, GPL off e VRAM intactos.

## O que funciona de verdade (caminhos existentes reutilizados)
- Painel lateral direito deslizante (~46% da largura, fundo ~85% opaco,
  âmbar #E58E26), slide-in ~200 ms por relógio manual (não depende da
  animation scale do Android). HUD compacto único no canto superior
  esquerdo: "29 FPS | 33.4 ms | 38°C" (temp. real da bateria).
- Cabeçalho QUICK MENU · PROJECT BIOHAZARD + engrenagem (abre Controles)
  + bateria % real + relógio + ✕. 4 abas com ícones vetoriais.
- Desempenho: sparkline de frame time (60 amostras de 100 ms derivadas do
  FPS nativo), CPU % real do processo (/proc/self/stat), RAM % livre real
  (ActivityManager), térmica = status do PowerManager + temp. da bateria
  (rotulado), switch HUD, pílulas Trava de FPS 30|40|Livre (48/60 atuais
  ganham pílula própria), botão Limpar RAM.
- Livre = cap 0, sentinela "uncapped" que o pacer (hp_d3d11.cpp) e o
  ThermalPolicy já tratavam; FpsCap/Launcher/parse nativo de seed agora
  conhecem o mesmo domínio {30,40,48,60,0}.
- Capturas: Capturar Tela PNG (PixelCopy existente, menu fecha antes,
  Pictures/RE7Recomp via MediaStore, Toast) + exportar log + miniaturas
  reais das últimas 6 capturas (MediaStore loadThumbnail).
- Controles: touch on/off, sensibilidade (nativeSetMouseSens), vibração
  (nativeSetRumbleMode), opacidade/escala touch, editar/redefinir layout.
- Energia: bateria/térmica, backup do save (AutoBackup existente, mesmo
  caminho/prefs do Launcher), salvar cache JIT (nativeSyncCaches),
  .pdata em segundo plano, sair p/ Launcher (confirmação 2 toques),
  voltar ao jogo. Nenhuma ação do drawer antigo foi perdida.
- Navegação: toque + D-Pad/analógico/hat + A confirma, B/X fecha,
  LB/RB troca de aba; com o menu aberto, teclas/sticks/mouse não vazam
  para o jogo (dispatchKeyEvent/dispatchGenericMotionEvent consomem;
  volume passa).

## Placeholder honesto (sem fonte/caminho real nesta build)
- GPU %: "--" (Mali/PanVK sem fonte de utilização; subtítulo diz isso).
- Nitidez CAS: switch desabilitado e rotulado "Indisponível nesta build
  (sem caminho CAS)" — não existe caminho CAS/sharpening no DXVK daqui.
- Limpar RAM (memshed): o shed nativo é automático (MemAvailable baixo)
  sem gatilho JNI manual; o botão faz GC real do heap Java e mostra a
  RAM livre medida depois. Não promete delta. O subtítulo diz isso
  nos 5 idiomas ("Só GC do Java · memshed nativo é automático") — não
  afirma liberar pools/cache, que é o shed nativo automático.
- Pausar o Jogo: linha desabilitada rotulada (menu nunca pausa a tela;
  não há caminho de pausa do usuário).

## Strings
38 chaves novas nos 5 idiomas (values, de, pt-rBR, zh-rCN, es), paridade
de chaves e format specifiers verificada por script.

## Testes locais
- Sem javac/Android SDK nesta máquina: nenhum build local alegado.
- tools/TestFpsCap.java atualizado p/ o domínio com Livre; lógica
  espelhada em Python contra as mesmas expectativas: ALL OK.
- Paridade de strings/format specifiers: ALL OK. git diff --check: ok.
- python3 tools/audit_clean_tree.py: PASS (216 arquivos).
- Prévia rotulada (mock, não screenshot):
  ~/workspace/re7-previas-quickmenu-20261217/quick-menu-novo-preview.png
  (a prévia pegou um overflow real da aba Desempenho sobre o rodapé;
  alturas comprimidas no Java e na prévia).

## Riscos / a provar no celular
- Compilação Java/Android não provada localmente (só CI/celular provam).
- Livre sem trava esquenta mais; teto térmico adaptativo continua valendo.
- Backup a partir do processo :game usa o mesmo lock por processo do
  AutoBackup; fluxo normal (Launcher fechado) não contende.
- Emoji nos botões Capturar/Limpar depende da fonte de emoji do aparelho.
