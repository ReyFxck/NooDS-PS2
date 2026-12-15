# Laboratório PCSX2 (NooDS-PS2)

O objetivo é comparar revisões em condições reproduzíveis e localizar
regressões, inclusive nas transições de menu, sem depender exclusivamente
de testes manuais no NetherSX2 ou do FPS do computador anfitrião.

## Estado atual

- Configuração, protocolo do ELF, entradas por frame, comparador e testes
  portáveis estão versionados neste repositório.
- Em 2026-12-15, o PCSX2 Qt oficial 2.8.2 iniciou com sucesso no worker
  Linux sem monitor, HostFS reconheceu os dumps pessoais, e o ELF normal
  chegou ao primeiro frame com o preset compatível abaixo. Não interpretar
  tempo emulado como medição exata de PS2 real.
- O PCSX2 é um emulador, não uma réplica ciclo a ciclo do console. Usar
  clock nominal e desativar speedhacks aproxima as condições, mas não
  garante tempos, caches, latências de dispositivos ou GS iguais ao PS2 real.

## Configuração persistente

O preset está em `tools/pcsx2-lab/PCSX2.ini`. O runner cria uma pasta
temporária independente por execução e não altera a instalação pessoal:

- EE Cycle Rate 0 (nominal), Cycle Skip 0; fast CDVD, MTVU,
  INTC spin, wait-loop, mVU flag hack, patches, cheats e gamefixes
  desativados. **Instant VU1 fica ligado** por compatibilidade de boot:
  desligá-lo reproduziu travamento na construção do core; ativá-lo
  isoladamente permitiu o primeiro frame. Isso não representa timing
  fiel da VU1. Use `--strict-vu-timing` somente para diagnóstico.
- GS software (Renderer 13), resolução nativa; não desativar o GS, porque
  a apresentação e os uploads fazem parte do programa real.
- EE/IOP/VU recompilers normais do PCSX2. O preset EE interpreter, ativado
  por `--ee-interpreter`, é exclusivamente para investigação; seus tempos
  não devem ser misturados com o preset de recompilação.
- HostFS habilitado, inicialização limpa, sem savestate, saída de som
  do anfitrião nula (sem alterar o SPU do DS). No runner nativo, o ELF
  usa seu fluxo normal com RTC e controle normais. O modo especial
  opcional fixa RTC, save inicial e entradas por frame.
- Nenhum frameskip é introduzido no NooDS; o caminho de apresentação GS
  continua executando. O modo de laboratório é opt-in (`--lab`).

## Pré-requisitos

Linux com PCSX2 Qt recente que aceite `-nogui -batch -datapath -elf
-gameargs -logfile` e Xvfb (`xvfb-run` e xauth). A interface fica em
display virtual, sem monitor; `-nogui` sozinho não garante ausência de
janela de renderização. Use uma versão fixa do PCSX2 para todas as
comparações. Consulte https://pcsx2.net/docs/usage/command-line/.

Mantenha **fora do repositório** os dumps pessoais de BIOS, firmware, ROM
e save. O runner não baixa nem publica esses dados. Estrutura esperada:

```
/dados/ps2-bios.bin         # BIOS PS2, 4 MiB
/dados/noods/
  bios9.bin                 # 4 KiB
  bios7.bin                 # 16 KiB
  firmware.bin              # 256 KiB
  game.nds
  game.sav                  # opcional; cópia nova a cada execução
/builds/base/
  noods-ps2-release.elf
  noods-ps2-profile-level1.elf
  noods-ps2-profile.elf
/builds/candidato/
  noods-ps2-release.elf
  noods-ps2-profile-level1.elf
  noods-ps2-profile.elf
```

Para o modo opcional, as duas revisões **devem incluir o protocolo LAB_V1**.
Para ambos os modos, compilar com as mesmas opções por variante. ELFs históricos anteriores ao
laboratório não escrevem DONE e não podem ser comparados diretamente
pelo novo runner. A primeira revisão com LAB_V1 é a baseline para esse modo opcional; o runner nativo aceita também ELFs anteriores.
Os artefatos continuam vindo do CI PS2 normal.

## Caminho padrão: ELF normal (sem laboratório dentro do core)

O usuário prefere o executável normal e o profiler existente. O runner
`tools/pcsx2_native.py` recebe ELFs de qualquer revisão, inclusive
anteriores ao protocolo LAB_V1. Não passa `--lab`, não altera o código
do guest, não força frameskip, não modifica RTC, não carrega savestates,
e termina externamente após ler o checkpoint solicitado no log nativo.

```sh
python3 tools/pcsx2_native.py \
  --pcsx2 /caminho/pcsx2-qt \
  --ps2-bios /dados/ps2-bios.bin --workload /dados/noods \
  --baseline /builds/base --candidate /builds/candidato \
  --out ./native-ab-01 --frames 600 --timeout 180
```

As três variantes normais são testadas separadamente, sempre o mesmo
nível contra o mesmo nível. `--variants debug` é apenas diagnóstico,
não uma medição de desempenho. `--legacy-datapath` existe para versões
Linux antigas sem o argumento `-datapath`, mas não é o preset validado.
O resultado aponta o último estágio, hashes CT16, tempos nativos,
arquivo de perfil e eventual divergência. O timeout nunca conta como
sucesso. Uma diferença de RTC/input pode causar divergência legítima.

### Worker Linux isolado sem X11 Unix socket

Foi usado PCSX2 Qt 2.8.2, AppImage oficial:

- URL: https://github.com/PCSX2/pcsx2/releases/download/v2.8.2/pcsx2-v2.8.2-linux-appimage-x64-Qt.AppImage
- SHA-256: `0c46bb6a88aa2782b10853a7b07cf3387ba99cbef2b966372cd2315b8571abea`
- Extração sem FUSE: `chmod +x pcsx2.AppImage && ./pcsx2.AppImage --appimage-extract`.
  Executar `squashfs-root/AppRun`.
- Xvfb oficial Debian 13: https://deb.debian.org/debian/pool/main/x/xorg-server/xvfb_21.1.16-1.3+deb13u4_amd64.deb .
  Pode extrair com `dpkg-deb -x xvfb.deb xvfb-extracted` sem instalação global.
  Precisa de dependências Xorg, xauth, xdpyinfo e Mesa llvmpipe.
- PCSX2 2.8.2 acrescenta `PCSX2/` ao `-datapath`: o preset e BIOS
  devem estar em `data/PCSX2/inis/PCSX2.ini` e `data/PCSX2/bios/`.
  O runner prepara automaticamente.
- Neste worker o Qt offscreen abriu o CLI mas não o GS. Xvfb com X11
  autenticado em display TCP local e llvmpipe funcionou com GS software.
  O script abaixo é **exclusivamente para worker isolado**; em uma
  máquina comum use `xvfb-run` com socket Unix. Nunca use `-ac`.

```sh
NOODS_ISOLATED_DISPLAY=1 XVFB_BIN=/caminho/xvfb-extracted/usr/bin/Xvfb \
  tools/pcsx2-lab/run-isolated-display.sh \
  python3 tools/pcsx2_native.py --no-xvfb \
  --pcsx2 /caminho/squashfs-root/AppRun \
  --ps2-bios /dados/ps2-bios.bin --workload /dados/noods \
  --candidate /builds/candidato --out ./native-smoke --frames 60
```

Não colocar BIOS, firmware, ROM, save, capturas de memória, dumps ou
arquivos pessoais neste repositório. As entradas privadas já fornecidas
devem permanecer no ambiente autorizado.

### Diagnóstico observado em 2026-12-15

ROM pessoal de teste com gameCode AWRE, BIOS PS2/DS e firmware aceitos.
Revisão 3fe889b e anterior f74a853: o perfil estrito chegou à construção
do core mas não ao primeiro frame. A revisão atual falhou no mesmo
estágio nas três variantes e também com intérprete EE. Teste isolado
do Release, 12 s por opção:

| Opção ativada isoladamente | M2 | Primeiro frame/GS |
|---|---|---|
| WaitLoop | não | não |
| IntcStat | não | não |
| vuFlagHack | não | não |
| vu1Instant | sim | sim |

Todos os outros speedhacks foram desativados durante esta série. O
preset compatível mantém apenas Instant VU1, sem overclock, cycle skip
ou MTVU. Isso resolve o bloqueio observado no boot, mas não é prova de
compatibilidade completa nem de fidelidade ciclo a ciclo. O tempo do
worker e a medição do clock guest são distintos.

### Smoke test nativo, preset compatível

Os três ELFs da CI 49655942902 (revisão 3fe889b) atingiram frame 60
sem `--lab`. Todos retornaram top=A7039DC5, bottom=A7039DC5,
ciclos DS=33611400. FPS observado nos 59 frames após o frame inicial:
Release 3,90; Profile L1 3,35; Profile L2 3,30. São números da execução
emulada neste worker, **não FPS físico do PS2 nem ganho entre revisões**.
O trecho inicial ainda não cobre a transição do menu. A comparação
de desempenho exige trechos equivalentes mais longos, várias medições
e análise dos gargalos do profiler.

### Primeira comparação nativa A/B (300 frames)

Profile L2 da revisão anterior aos dois últimos lotes (6615365, CI
49649622550) contra 3fe889b (CI 49655942902), preset compatível e sem
input. Cada revisão executada uma vez a partir do boot, sem save
anterior. Ambas chegaram ao frame 300 sem erro detectado.

| Frame final da janela | Base FPS | Atual FPS | Base core ms | Atual core ms |
|---:|---:|---:|---:|---:|
| 60 | 3,32 | 3,30 | 300,17 | 302,09 |
| 120 | 4,75 | 4,70 | 209,79 | 211,74 |
| 180 | 4,28 | 4,26 | 232,53 | 233,91 |
| 240 | 7,21 | 7,11 | 137,88 | 139,72 |
| 300 | 24,48 | 24,36 | 39,95 | 40,15 |

Os hashes de ambas as telas e ciclos DS coincidiram nos cinco
checkpoints (168057000 ciclos no frame 300). A média acumulada dos
299 frames após o inicial foi 5,41 vs 5,37 FPS no guest. Não há ganho
demonstrado neste boot: pequena diferença desfavorável à revisão atual,
mas uma única repetição não mede variabilidade. A mudança de imagem nos
frames 240 e 300 ainda não confirma chegada ao menu ou seu teste de
transição. No frame 300 atual, GPU2D A/B 5,94/0,52 ms, ROM I/O 0,00 ms,
getFrame 0,65 ms, upload GS 0,11 ms, present 0,01 ms. Investigar primeiro
o núcleo CPU/JIT e GPU2D durante as janelas lentas, não reduzir
apresentação arbitrariamente. Tempos do guest no PCSX2 não são medição
de um PS2 físico.

## Modo opcional de checkpoints determinísticos (LAB_V1)

O protocolo especial anterior continua disponível para regressões
controladas, mas **não é o caminho padrão de teste** e não deve ser
necessário para depurar ELFs normais.

```sh
python3 tools/pcsx2_lab.py \
  --pcsx2 /caminho/pcsx2-qt \
  --ps2-bios /dados/ps2-bios.bin \
  --workload /dados/noods \
  --baseline /builds/base --candidate /builds/base \
  --out ./lab-smoke-01 --variants release \
  --frames 120 --warmup 60 --repeat 1 --timeout 900
```

Para confirmar a configuração inicial, executar o **mesmo ELF** dos
dois lados. Verificar se ambos atingem DONE, os checkpoints são
idênticos e os logs identificam a revisão correta. Caso falhe, começar
por stdout.txt, emulog.txt e pcsx2-effective.ini (se disponível); não
alterar o core para mascarar um problema de configuração.

## Comparação de três variantes

```sh
python3 tools/pcsx2_lab.py \
  --pcsx2 /caminho/pcsx2-qt \
  --ps2-bios /dados/ps2-bios.bin \
  --workload /dados/noods \
  --baseline /builds/base --candidate /builds/candidato \
  --out ./lab-ab-01 --frames 600 --warmup 120 --repeat 3
```

Isso produz 18 sessões isoladas (3 variantes × 2 revisões × 3
repetições), alternando A/B e B/A. Use `--variants release` para a
comparação de desempenho geral, nível 1 para profiling leve e nível 2
para diagnóstico detalhado. Não compare diretamente tempos de variantes
diferentes. O timeout é por sessão; pare imediatamente em falhas de
boot ou de protocolo.

## Transições e input reproduzível

Com `--events /dados/events.txt`, o arquivo de cenário tem quatro
colunas decimais por linha: frame absoluto, máscara completa de teclas
DS, x e y do toque. `-1 -1` significa sem toque. Exemplo genérico (não
calibrado para um jogo específico):

```text
# frame keys x y
180 1 -1 -1      # pressionar A
184 0 -1 -1      # soltar A
300 0 120 80     # tocar tela inferior
304 0 -1 -1      # soltar toque
```

Máscaras: A=1, B=2, Select=4, Start=8, Right=16, Left=32, Up=64,
Down=128, R=256, L=512, X=1024, Y=2048. Cada entrada permanece ativa
até o próximo evento. A sequência é aplicada antes de executar o frame;
não depende de velocidade do host. Ajustar os frames à sequência real
do menu usando um primeiro perfil. Sem eventos, apenas boot sem input.
Após calibrar, guardar o arquivo de eventos no repositório apenas se
não contiver dados do save/ROM ou outras informações privadas.

## Leituras e resultados

- `manifest.json`: SHA-256 do PCSX2, BIOS, firmware, ROM, save inicial,
  cenário e preset; digest dos ELFs registrado em cada resultado.
- `checkpoints.tsv`: revisão, variante, frequência do clock do guest,
  60-frame windows, ticks do core acumulados e máximos, frame do pior
  tempo, hash CT16 independente de cada tela, ciclo DS, PC de ARM9/ARM7,
  estado do JIT e gate failure; DONE somente depois de apresentar o último
  frame e tentar salvar.
- `summary.json`: primeira divergência, mediana, intervalo entre
  repetições, pior frame e tempo médio por janela (incluindo transições).
- `stdout.txt` e `emulog.txt`: diagnósticos adicionais. Os arquivos de
  profiling L1/L2 são preservados pelo runner (quando emitidos).
- `host_wall_seconds` mede duração de execução no computador, incluindo
  inicialização. Não é o FPS de um PS2. `guest_core_ms` mede o trecho
  emulado do core com o relógio do SDK PS2; não inclui obtenção de frame,
  upload GS, flip, I/O de relatório ou inicialização. Os demais tempos
  continuam disponíveis no profiler nativo. Validar contra PS2 real.
- Se hashes, PCs ou ciclos divergem, ou um gate falha, não classificar
  as diferenças de tempo como ganho até investigar. Hashes a cada 60
  frames detectam muitas diferenças, mas não equivalem a uma prova de
  exatidão de todos os frames nem de memória/som. Uma mediana menor
  com grande variação entre repetições também é inconclusiva.

## Automação e continuidade

A suíte portátil roda via `make -C tests test`; inclui a validação
dos parsers e comparadores nativos e opcionais, e uma simulação de
processo PCSX2 apenas para testar DONE/erro/limpeza. Não confundir esse teste com emulação
real. Os dados privados ficam apenas na máquina de execução. Para
automatizar cada nova build, o runner Linux pode buscar os artefatos
do CI e executar este comando com pastas de baseline/candidato.
Não configurar runners self-hosted não isolados em repositório público
nem publicar BIOS/ROM em artefatos. Adicionar disparo automático
somente quando o ambiente de testes autorizado estiver pronto.

Este documento e o preset são a referência para chats futuros:
não depender de configurações salvas apenas numa conversa.
