# Auditoria das 4 suspeitas da tela preta (pós-0.5.17)

Data: 2026-12-17. Clone `~/workspace/re7-integra2`, branch
`exp/integra-fila-0516`. Base da evidência:
`TELA_PRETA_SUSPEITAS_REPORT.md` (0.5.15/0.5.16 tela preta, só HUD;
0.5.17 com as 4 desligadas voltou a ter imagem no celular do Eai).

## Veredito

**Nenhuma das 4 é religada por padrão.** Religar exige prova de
inocência, e prova aqui é bisect no celular (um por vez, imagem +
`RemoteStorage #13` completo no log) — nenhum log de bisect existe
ainda. Auditoria de código não achou bug óbvio em nenhuma, mas
"não achei bug lendo" não é prova: a truncagem em 8 chars do #13
também não tinha bug óbvio e aconteceu. Defaults intactos:

- JIT-deep + cache v6/v7: `W64_JIT_DEEP` unset = off
  (`jit/src/lower.rs:jit_deep_enabled`, OnceLock); cache
  `CACHE_VERSION=8`, `PREV=5`, v6/v7 nunca carregam/migram, só
  stale-manifest (`jit/src/cache.rs`); sessão deep usa arquivo `d1`
  separado. Direct-link idem (`jit/src/arena.rs`).
- NEON copy: `HP_NEON_COPY=0` por padrão
  (`black_screen_suspects_defaults()`); argumento de overlap
  re-conferido (bloco 64 B lê tudo antes de gravar; tail sobreposto
  lê bytes originais com a garantia de distância do caller; overlap
  próximo cai pra libc). Host x86 testa o fallback libc, **não** o
  caminho NEON aarch64 — mais um motivo pra não religar sem bisect.
- Dircache: `HP_DIRCACHE=0` por padrão; TTL 250 ms, invalidação nas
  nossas mutações + geração anti-reinsert. Metadado guest-visível
  continua sendo mecanismo plausível pré-#13.
- IO cache: `HP_IO_CACHE=0` por padrão desliga pak LRU **e** o save
  memcache do `io_cache.c` (master switch); na prática só o pak tem
  caller (`k32_file.c`), o save servido é o cache próprio do
  `steam.c`, que roda depois do #13 e fica ligado (como já
  registrado). Bloco/offset errado continua mecanismo plausível.

## O que mudou nesta passada

Só evidência de log: a linha `[tela-preta]` imprimia sempre
"off by default", mesmo numa sessão de bisect com override — o log
não provava qual suspeita estava religada. Agora imprime o estado
efetivo pós-`env_from_property()` + defaults:

```
[tela-preta] suspects effective: W64_JIT_DEEP=0(unset) HP_NEON_COPY=0 HP_DIRCACHE=0 HP_IO_CACHE=0 ...
```

## Bisect (um teste por vez, quando o Eai mandar)

Via `debug.re7recomp.env`, nesta ordem (menor mecanismo primeiro):
`HP_NEON_COPY=1`, depois `HP_IO_CACHE=1`, `HP_DIRCACHE=1`, por
último `W64_JIT_DEEP=1`. Cada sessão: imagem do jogo + #13 completo
+ linha `[tela-preta] suspects effective:` mostrando só aquela =1.
A que trouxer a tela preta de volta é a culpada e só ela fica
desligada; as provadas inocentes religam por padrão numa build
seguinte, com bump.

## Testes locais

- `tools/test_wave13.c` e `tools/test_io_cache.c` (host, ASan/UBSan):
  ver commit. Cobrem semântica/invalidação/kill-switches, não o
  caminho NEON aarch64 nem o guest real.
- `cargo test` em `jit/`: ver commit (defaults deep off).
- Sem SDK Android local: compile do `android_main.c` é CI.
