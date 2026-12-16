# Tela preta só com contador + NPE/surface detached — fix local

Branch `exp/fix-tela-preta-surface`, worktree `~/workspace/re7-tela-preta`,
base `def32f2` (0.5.15-exp/code 56). **Local apenas, nada subido.**
Zero alteração em ResizeBuffers/swapchain/resolução/`re7.exe`
(única ocorrência da palavra swapchain no diff é comentário).

## Evidência do log (re7-log-20261216-161618)

- Guest apresenta continuamente a ~48 fps por 64 s (presents 1→1000+,
  p50 ~20,8 ms, HUD Android visível): não é falha de present/surface.
- Guest nunca progrediu: sem leitura de save, sem WASAPI/XAudio2,
  sem MF/intro, `io=0/remote=0/mf=0` após a 1ª janela. Nas sessões boas
  0.5.13 (cache JIT v5), save+áudio aconteciam ~0,2 s após a swapchain.
- Primeira sessão com codegen/cache **v6** (jit-deep): 285079 funções
  carregadas do cache v6. Config também mudou (720p/balanced/48/VRAM
  2048 vs 540p/low/30/1800), então a atribuição não é 100% isolada.
- `paused (surface detached, heap purged)` = caminho normal de pause.
- NPE `deliverResultsIfNeeded ... Bundle.getString on null` no retorno
  do document picker: bug conhecido do framework Xiaomi, capturado e
  logado pelo próprio framework (resultado ainda entregou, o log foi
  exportado). Guard existia na Launcher, faltava no Re7Activity.

## Causa tratada (mecanismo provado no código, confirmação é no celular)

`compute_live_flags` (jit/src/lower.rs) tratava CALL/RET como
flag-killing em modo NT pela ABI Win64. Funções internas podem passar/
retornar estado em flags (`stc; ret` + caller `jc`, callee lendo CF).
Isso era mascarado porque STC/CLC/CMC/ADC/SBB/MUL/PTEST/SHLD/SHRD/
RCL/RCR/SAHF definiam as flag vars sem gate e o flush na fronteira
carregava o valor exato. O jit-deep (v6) completou o dead-flag gating
desses mnemônicos: produtor antes de CALL/RET cujo resultado o outro
lado lê passou a ser "morto", nunca definido, e a fronteira flushava
flag var stale — corrupção silenciosa de estado do guest, compatível
com loading travado apresentando preto.

## Correções

1. **jit/src/lower.rs** — CALL/RET são barreiras de liveness de flags
   nos dois modos. DFE/fusão intra-função continuam; flag state exato
   em toda fronteira de função. Teste de regressão
   `flags_live_across_call_and_ret` (stc;ret, adc;ret, stc;call,
   flags sobrescritas continuam mortas).
2. **jit/src/cache.rs** — cache **v7** (RE2JIT07). v6 deliberadamente
   NÃO é geração anterior: nunca migra nem carrega como AOT (só lista
   de VAs do stale-manifest, recompilado). Geração anterior continua
   v5 (último codegen provado no aparelho): cache v5 migra pra v7,
   AOT v5 carrega como fallback. Teste de candidatos atualizado +
   assert de que v6 nunca semeia v7.
3. **android/native/android_main.c** — `attach_surface()` retorna
   sucesso; surface nula no resume não vira detach+unpause (tela preta
   apresentando em janela nenhuma). Fica pausado e o handler
   WINDOW_RESTORED/SHOWN/EXPOSED reanexa.
4. **Re7Activity.java** — guard de extras nulos no onActivityResult
   (igual ao da Launcher) antes do super.
5. **runtime/src/steam.c** — FileDelete tinha unlink duplicado da
   integração; o 2º sempre falhava e sobrescrevia `r=0`. Um unlink só,
   invalidando os dois caches.

## Testes/auditoria

- `tools/test_io_cache.c` compilado e rodado no host: **ALL OK**
  (save/pak/mutation/growth/sequential/stress).
- Rust: toolchain localizada em `~/.cargo/bin` (fora do PATH);
  `cargo test` executado — ver seção de bloqueantes abaixo.
- Java/C: sem SDK local; diff revisado manualmente, balanceamento ok.
- Auditoria do diff: 5 arquivos, nada em ResizeBuffers/swapchain/
  resolução/re7.exe.

## Não provado / riscos

- Que o flag-gating é *a* causa da tela preta: mecanismo é real e é a
  única mudança semântica nova capaz de travar o guest sem crash, mas
  preset 720p/balanced/VRAM2048 e save ausente (prefetch save=0)
  também mudaram. Só o teste no celular confirma.
- Custo: flag computations antes de call/ret não são mais eliminadas
  (volta ao comportamento pré-jit-deep nessa fronteira). FPS não
  prometido.
- Cache v7: primeira boot migra o v5 (277 MiB) se existir; sem v5,
  recompila frio usando a ordem de VAs do v6.

## Teste único essencial (quando ele autorizar build + bump de versão)

Subir com bump (não reusar 56), abrir o jogo na mesma config do log
(720p/balanced/48) e confirmar: passa do preto, lê save, áudio/menu
aparecem. Se continuar preto, próximo suspeito é preset/VRAM ou pak
cache — aí o log novo decide.

## Bloqueantes do revisor — corrigidos (2ª rodada, local)

1. **Tipos `FLAG_CF`/`FLAG_ZF`** (`jit/src/lower.rs`): a 1ª rodada
   trocou as constantes `u64` de `cpu.rs` por `RflagsBits::CF/ZF`
   (`u32` do iced-x86) em 7 pontos — 4 nos closures `extract`
   (máscara `u64`, load de flags + POPFQ) e 3 em `c.flags = ...`
   nos testes. Não compilava (7× E0308, reproduzido). Revertido pra
   `FLAG_CF`/`FLAG_ZF`, consistente com `FLAG_SF/OF/PF/AF/DF` vizinhos.
   `RflagsBits::*` continua onde o tipo é `u32` (liveness/`flag_live`).
2. **Flush de flags NT em CALL/RET** (`flush_state_for_call_or_ret`):
   mesmo com liveness corrigida, em modo NT (`identity_mem`) o flush
   era pulado salvo `writes_df` — o valor exato ficava nas vars do
   Cranelift e callee/caller relia `cpu.flags` stale. Agora flush
   sempre que `writes_flags`, nos dois modos (mesma teoria ABI
   descartada na liveness). Regressão de execução NT adicionada ao
   teste `flags_live_across_call_and_ret`: `stc;ret` (CF 0→1),
   `clc;ret` (CF 1→0), `xor eax,eax;ret` (ZF=1, CF=0) conferindo
   `cpu.flags` na saída — caminho de flush compartilhado CALL/RET.
3. **Áudio no resume via surface** (`android/native/android_main.c`):
   se a surface ainda era nula no `DID_ENTER_FOREGROUND`, o retry
   `WINDOW_RESTORED/SHOWN/EXPOSED` reanexava e despausava a WSI mas
   nunca retomava o áudio pausado no background (imagem sem som até
   o próximo ciclo). Sequência única `resume_with_surface()`
   (`g_w64_paused=0` + `hp_wsi_pause(0,0)` +
   `SDL_ResumeAudioStreamDevice` + `WM_ACTIVATEAPP 1`) usada nos
   dois caminhos; `g_w64_paused` só limpa quando a surface anexa.

### Testes (2ª rodada)

- Toolchain: `~/.cargo/bin/cargo` 1.100.1 (não estava no PATH).
- `cargo test` em `jit/`: **38 passed, 0 failed** (incl.
  `flags_live_across_call_and_ret` com a regressão NT nova).
  3 warnings pré-existentes (cache.rs/lib.rs/precompile.rs).
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (190 files)**.
- C: sem headers SDL3/NDK locais — sem compile local; símbolos do
  helper todos declarados acima dele no arquivo (conferido).
  Prova de build continua sendo o CI, após autorização + bump.
- Nada subido; sem toque em ResizeBuffers/swapchain/resolução.
