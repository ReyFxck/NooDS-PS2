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
  desativados. **Instant VU1 fica desligado** após a correção do envio
  VIF1 por DMA. O modo `--strict-vu-timing` é o padrão. Use
  `--instant-vu1` apenas para comparar com ELFs históricos que ainda
  travam sem essa opção (ambas as revisões devem usar o mesmo preset).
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
  --out ./native-ab-01 --frames 1800 --timeout 480 --require-vu1
```

As três variantes normais são testadas separadamente, sempre o mesmo
nível contra o mesmo nível. `--variants debug` é apenas diagnóstico,
não uma medição de desempenho. `--legacy-datapath` existe para versões
Linux antigas sem o argumento `-datapath`, mas não é o preset validado.
O resultado aponta o último estágio, hashes CT16, tempos nativos,
arquivo de perfil, status do autoteste VU1 e eventual divergência.
`--require-vu1` rejeita uma execução sem autoteste aprovado ou com
fallback VU1 registrado. Deixe de usar esse gate para builds VU1=0. O timeout nunca conta como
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
preset compatível da época mantinha apenas Instant VU1, sem overclock,
cycle skip ou MTVU. Isso resolve o bloqueio observado no boot, mas não é prova de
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

### Correção da VIF1/VU1: Instant VU1 não é mais necessário para o boot

O código anterior escrevia MSCAL, FLUSHE e MARK juntos via SQ no
FIFO VIF1. FLUSHE pode bloquear até terminar a microexecução. Em
PCSX2 2.8.2, WriteFIFO_VIF1 chama VIF1transfer e tem uma asserção
indicando que stalls nesse caminho não estão implementados. Já o
caminho normal de DMA VIF1 continua a transferência quando a VU acaba.
Referência: https://github.com/PCSX2/pcsx2/blob/v2.8.2/pcsx2/FiFo.cpp
e https://github.com/PCSX2/pcsx2/blob/v2.8.2/pcsx2/Vif_Codes.cpp.

O backend usa agora um pacote DMA normal do canal VIF1, buffer estático
alinhado e sincronização cache via PS2SDK, espera limitada pelo canal
DMA e pelo VIF_STAT/MARK antes de ler resultados. Preserva o microprograma,
autotestes de geometria e fallback EE; não reinicializa VIF1/VU0 nem
altera frameskip. O timeout não permite reusar o pacote ainda em trânsito.
A biblioteca libdma integra o link.

Verificação local: ps2dev v2.0.0 (GCC EE 15.2.0), PCSX2 2.8.2,
mesmo workload e perfil L2. Antes da correção, compilado no mesmo
toolchain, com Instant VU1 desligado, parou entre Constructing NooDS core
e M2 (timeout de 15 s). Depois, autoteste VU1 aprovado, M2/M4/M5
alcançados, frame 60 com hashes A7039DC5/A7039DC5 e 33611400 ciclos,
iguais aos do CI com o preset antigo. Isso comprova a correção do boot
nesse emulador, não fidelidade ao hardware físico, ganho de FPS ou
validação de todos os lotes VU1 possíveis.

Teste longo nativo sem input: CI 3fe889b (Instant VU1 ligado) versus
candidato DMA local (Instant VU1 desligado). Ambos atingiram 1800 frames,
com os 30 checkpoints CT16/ciclos DS idênticos, sem erros registrados.
Último checkpoint: top=8E4BEC20, bottom=969607D8, ciclos=1008342000.
Os relatórios finais registraram VU1matrix: 16 lotes qualificados,
16 verificados, 21 rejeitados, estado EE faster; VU idle, em ambos.
Isso valida também a execução real de lotes de matrizes, além do
autoteste. FPS acumulado 8,12 em ambos (não usar como benchmark de
gameplay: a abertura ainda está em execução, toolchains e presets
distintos e sem repetições). Os 25 executáveis da suíte portátil e
12 testes Python foram aprovados.

Smoke do artefato oficial da CI 49667724674 (6993199): Release,
Profile L1 e Profile L2, Instant VU1 desligado e gate `--require-vu1`.
Todos atingiram frame 60, autoteste aprovado, top/bottom A7039DC5,
33611400 ciclos, zero erros registrados. O teste longo 1800 e o
cenário de 1440 frames com input foram realizados no candidato local,
não nas três variantes do CI.

Toolchain local reproduzível:
https://github.com/ps2dev/ps2dev/releases/download/v2.0.0/ps2dev-ubuntu-latest.tar.gz
(extrair, exportar PS2DEV, PS2SDK=$PS2DEV/ps2sdk, GSKIT=$PS2DEV/gsKit,
adicionar bin, ee/bin, iop/bin, dvp/bin e ps2sdk/bin ao PATH e executar
`make -f Makefile.ps2 PROFILE=1 PROFILE_LEVEL=2 all`). Usar as mesmas
ferramentas para A/B; não misturar tempos de builds locais e CI como
evidência de ganho.

Medição de jogos: não tratar 60--300 frames da inicialização/Nintendo
presents como cenário de jogo. Separar intro, tela de título, menu,
transição e gameplay; observar janelas de 60 frames e piores frames.
Testar pelo menos 1800 frames quando necessário, pressionar Start/A
pelo controle normal em um cenário separado depois de confirmar a tela,
e comparar hashes/ciclos antes de afirmar ganho.

### Cenário real: pular abertura e medir SELECT MODE

Execução separada do teste sem input, ELF nativo Profile L2 com DMA
VIF1 e preset estrito. Usar o controle normal do PCSX2 dentro do mesmo
display Xvfb, sem protocolo no guest. O helper
`tools/pcsx2-lab/x11-pad.py` envia teclas via XTest exclusivamente
para PCSX2 no display isolado. Depende de libX11, libXtst e xwininfo.
Iniciar o runner em segundo plano no mesmo script do display; ler
`emulog.txt` e, ao observar o checkpoint indicado, emitir a tecla
por 1,2 segundos de host. Essa entrada externa não é exata ao frame:
confirmar a cena visualmente antes de comparar tempos.

| Checkpoint observado | Tecla X11 | Controle DS | Objetivo |
|---:|---|---|---|
| 540 | l | A | pular a abertura |
| 720 | Return | Start | sair do título |
| 840 | l | A | dispensar o aviso e abrir Battle Menu |
| 1020 | l | A | abrir a opção Campaign |
| 1200 | l | A | selecionar New Game |

Exemplo dentro do display isolado:
`python3 tools/pcsx2-lab/x11-pad.py l 1.2`.
Capturas de tela para conferência podem ficar em pasta privada;
não colocar imagens do jogo, dumps ou saves no Git.

| Final da janela | Cena observada | FPS | core ms | GPU2D A+B ms | GPU3D ms |
|---:|---|---:|---:|---:|---:|
| 600 | saída da abertura / título | 5,16 | 192,96 | 41,64 | 24,76 |
| 720 | título | 6,02 | 165,31 | 54,40 | 39,03 |
| 780 | transição título / SELECT MODE | 5,79 | 171,83 | 28,60 | 15,95 |
| 840 | SELECT MODE / aviso | 5,48 | 181,73 | 74,04 | 30,48 |
| 900 | Battle Menu completo | 4,88 | 204,02 | 76,50 | 40,10 |
| 960 | Battle Menu | 4,57 | 217,99 | 76,80 | 41,91 |
| 1080 | transição para Campaign (New Game) | 4,82 | 206,67 | 86,05 | 23,74 |
| 1140 | Campaign | 5,00 | 198,99 | 86,23 | 20,86 |
| 1260 | transição New Game | 6,72 | 147,91 | 47,96 | 7,03 |
| 1380 | introdução da campanha | 10,32 | 96,06 | 48,41 | 0,00 |

A janela 721–780 teve 10.059.304 instruções ARM9, 87,25% de cobertura
JIT, pico de 300,80 ms no frame 760. Na janela 901–960, o pico foi
241,77 ms (frame 946), com 192 linhas de cada GPU2D, 192 linhas de
render 3D, 24 polígonos e 906 tarefas naquele frame. Na janela 900
upload GS=0,11 ms, present=0,01 ms e ROM I/O=0,00 ms. A suspeita de
transições custosas é válida, **mas o menu estável também é lento**.
Detalhe do profiler no frame 900: text (A+B) 41,91 ms, composição
21,03 ms, sprites 14,67 ms, GPU3D 40,10 ms. Priorizar o caminho de
tiles de texto, composição alpha, sprites B e rasterização 3D;
CPU/JIT conforme cada janela, sem frameskip. Não somar subtempos para
estimar FPS, pois parte da instrumentação é amostrada/tem overhead.
A execução terminou no frame 1440, 24 checkpoints, autoteste VU1
aprovado, zero erros detectados; a introdução da campanha foi
confirmada visualmente após a última tecla A enviada pelo helper.
Ainda é uma sessão exploratória em PCSX2, não comparação A/B
repetida ou medição física.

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

## Cenários de menu no ELF normal (controle externo)

O runner nativo também pode enviar comandos de controle via X11 ao
PCSX2, sem injetar eventos no NooDS e sem usar o modo `--lab`.
O cenário versionado `tools/pcsx2-lab/scenarios/advwars-battle-menu.txt`
parte do boot e avança pela abertura, escolha inicial e Battle Menu.
O cenário `advwars-select-mode.txt` continua com mais confirmações.

```sh
NOODS_ISOLATED_DISPLAY=1 XVFB_BIN=/caminho/xvfb-extracted/usr/bin/Xvfb \
  tools/pcsx2-lab/run-isolated-display.sh \
  python3 tools/pcsx2_native.py --no-xvfb --require-vu1 \
  --pcsx2 /caminho/squashfs-root/AppRun \
  --ps2-bios /dados/ps2-bios.bin --workload /dados/noods \
  --baseline /builds/base --candidate /builds/candidato \
  --out /dados/native-menu-ab --variants level2 --frames 1020 --timeout 350 \
  --host-events tools/pcsx2-lab/scenarios/advwars-battle-menu.txt \
  --capture-checkpoints 600 780 900 960
```

Cada linha do cenário contém checkpoint de 60 frames, tecla PCSX2
e duração da pressão em segundos do host. A= `l`, B= `k`, Start=
`Return`. Requer display isolado; nunca simula teclas no desktop
do usuário. Capturas opcionais requerem ImageMagick (`import`) e
ficam na pasta privada de resultados, não no Git. Um checkpoint
perdido ou erro de input interrompe o teste. Capturas perdidas
são registradas separadamente.

A sequência é sincronizada pelo checkpoint observado, **não** pelo
frame em que o evento é recebido pelo DS: a latência do host e a
duração da tecla podem alterar animações e hashes após a primeira
entrada. Não confundir divergência provocada por input com erro
gráfico: repetir sem input para comparar hashes e confirmar a mesma
cena nas capturas. Não usar FPS da logo Nintendo como FPS do jogo.

O `result.json` registra eventos realmente enviados, capturas e
`windows` (métricas do resumo nativo associadas ao checkpoint de
encerramento da janela). O manifesto guarda a sequência, o preset e
a identidade dos insumos. Para comparar timings, mantenha a mesma
versão do PCSX2, mesmos ELFs por variante, cena e entradas.
Use `--repeat 3` para repetir cada par sequencialmente em ordem
A/B, B/A, A/B. O sumário agrega a mediana e a faixa observada de cada
métrica por janela somente se todos os pares e todas as baselines
coincidirem nos checkpoints. Caso contrário, preserva os resultados
individuais sem misturar cenas diferentes. Use
`--require-matching-checkpoints` para exigir correspondência no exit
code (especialmente sem input); com input externo, investigar antes
de concluir que uma divergência constitui bug. O FPS do host não entra
na comparação do core.

## Transições e input reproduzível (modo opcional --lab)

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

## Registro de bancada: 2026-12-15 (primeiro A/B do menu)

Baseline `f5d42372fbe8`, PS2SDK 2.0.0 / GCC 15.2.0, LEVEL=2,
PCSX2 2.8.2 com o preset estrito. O teste A/B foi feito com o ELF
normal e as três pressões do cenário Battle Menu. Ambas as execuções
alcançaram 1020 frames, passaram no autoteste VU1 sem Instant VU1 e
coincidiram em todos os 17 checkpoints CT16 e ciclos de DS. Num teste
separado sem input, os 15 checkpoints até 900 também coincidiram.

O primeiro candidato (cache esparso adaptativo, recorte dos tiles e
composição RGB5 em grupos em scanlines 3D) **foi rejeitado por custo**:
apesar de igualar as imagens amostradas, o tempo do core aumentou em
janelas relevantes do menu, portanto essas alterações não foram
promovidas para a versão principal.

| Checkpoint final | Core base (ms/frame) | Core candidato (ms/frame) | GPU2D A+B base (ms) | GPU2D A+B candidato (ms) |
| --- | ---: | ---: | ---: | ---: |
| 780 | 169,78 | 170,95 | 30,58 | 31,98 |
| 900 | 203,42 | 204,52 | 76,30 | 77,82 |
| 960 | 216,16 | 217,58 | 76,53 | 78,27 |
| 1020 | 221,16 | 222,57 | 82,28 | 83,95 |

São observações de uma execução por revisão, não uma análise
estatística ou uma medição física. A redução do FPS não vem de input
diferente nos checkpoints amostrados. A janela 900 da baseline
gastou aproximadamente 76 ms/frame em GPU2D e 40 ms/frame em GPU3D;
os dois somam mais da metade do tempo do core. Priorizar o perfil
desses caminhos antes de novas mudanças. Os arquivos integrais de
captura e os dumps permanecem privados.

### Segundo candidato: conversão RGB5 sob demanda

O primeiro lote foi desfeito. O segundo altera apenas a composição
mista do GPU2D: evita a conversão RGB5→RGB6 quando o blend alfa exato
já consome diretamente os dois RGB5. Preserva a ordem de janelas,
alpha 3D especial, brilho e as tabelas/cache existentes.

- Build local LEVEL=2, mesmas ferramentas e preset estrito.
- Teste sem input: 900 frames, VU1 aprovado, 15/15 checkpoints CT16
  e ciclos idênticos aos da baseline.
- Teste com cenário de menu: 1020 frames, VU1 aprovado, três inputs
  enviados. Os 9 checkpoints até 540 coincidiram; depois do primeiro
  input houve diferenças de animação e contagem de instruções. Portanto,
  os números abaixo são observações de cenas equivalentes visualmente,
  não um A/B determinístico nem uma prova de ganho de FPS.
- Testes portáveis de matemática e produção GPU2D passaram.

| Checkpoint final | Core base (ms/frame) | Core candidato (ms/frame) | GPU2D A+B base (ms) | GPU2D A+B candidato (ms) |
| --- | ---: | ---: | ---: | ---: |
| 780 | 169,78 | 169,96 | 30,58 | 29,79 |
| 900 | 203,42 | 202,77 | 76,30 | 75,90 |
| 960 | 216,16 | 216,49 | 76,53 | 76,05 |
| 1020 | 221,16 | 221,76 | 82,28 | 81,37 |

No perfil detalhado do frame 900, a composição do engine A passou
de 11,29 para 10,69 ms/frame (cerca de 5,3% nessa etapa). A variação
do core total é pequena e mista; não há ganho geral de FPS confirmado.
A micro-otimização é mantida por remover trabalho redundante sem
divergência no cenário sem input ou nos testes portáveis. Repetir
com `--repeat 3 --require-matching-checkpoints` quando houver um
cenário com input suficientemente estável e testar outras ROMs.

## Fixture próprio de regressão 2D (sem ROM comercial)

A partir do repositório, crie um workload privado contendo os dumps
pessoais `bios9.bin`, `bios7.bin` e `firmware.bin` e gere o ROM de
teste (não sobrescreve arquivos existentes):

```sh
python3 tools/make_ps2_test_rom.py /dados/fixture/game.nds --print-expected
```

O programa ARM9 original configura dois engines, tiles text 4bpp,
flips, duas camadas e alpha; ARM7 fica em loop ocioso. O cabeçalho e
programa são gerados sem dados de jogos comerciais ou logo Nintendo.
É um fixture **direct boot** para emuladores, não um cartucho oficial
nem um benchmark representativo de FPS de jogos (as duas CPUs ficam
em loops depois da configuração).
A referência escalar de RGB555 calcula os hashes CT16 estáticos
`809CADC5` e `E4EF2DC5`, respectivamente; não usa o renderer de NooDS.
O teste de CI recalcula esses valores, valida CRC e limites do ROM.

Execute o runner com o mesmo preset e `--workload /dados/fixture
--frames 120 --expect-ct16 809CADC5 E4EF2DC5 --require-vu1`.
O gate verifica todos os checkpoints desde 60 até o alvo; pode ser
usado com qualquer variante, sem depender de uma baseline. Para
cenas animadas, continue usando A/B e não aplique hashes estáticos.

## Seleção de janela e carga equivalente

`--measure-from 840` exclui as janelas encerradas até 840 do agregado
(não altera emulação nem cobertura dos hashes). A mediana de uma
janela só inclui pares e repetições com hashes/ciclos correspondentes
e exatamente as mesmas contagens de instruções ARM9 e ARM7 nessa
janela. Ausência dessas métricas ou diferenças de carga impedem a
agregação; os dados brutos permanecem no result.json. RELEASE não
tem todos os contadores de perfil, por isso serve a gates de imagem
e boot e não ao agregado detalhado. A validação de hash amostrado
não prova equivalência total do estado.

O runner gerencia as repetições sequencialmente. Se executar sessões
em displays diferentes para triagem rápida, inicie uma após a outra:
o PCSX2 2.8.2 pode falhar ao tentar criar a região de memória compartilhada
GS.mem simultaneamente. Isso é uma falha de inicialização do host,
não um bug do ELF; não apague a região de outras sessões em execução.

### Primeiro resultado do fixture

Baseline local (conversão RGB5 sob demanda, correspondente a d7dbb4e)
e primeira candidata de tiles executaram 120 frames no perfil L2,
sem Instant VU1: os hashes de cada tela nos frames 60 e 120
coincidiram com a referência escalar e os ciclos DS foram iguais.
A ROM gerada é pequena (28 KiB), não inclui dumps e pode ser gerada
novamente numa máquina limpa. Os testes do fixture e do runner são
incluídos na CI; a execução real requer os dumps privados e o PCSX2.

### CI, experimento de tiles e branch ociosa

A build d7dbb4e passou na CI (run 49671415893). Os artefatos reais
RELEASE, PROFILE L1 e PROFILE L2 foram baixados dessa execução e
testados no fixture original com o gate `--expect-ct16`: todos
chegaram ao frame 60, com VU1 aprovada, hash superior 809CADC5,
inferior E4EF2DC5 e 33.611.400 ciclos DS.

O experimento de cache esparso de tiles (materializar cores só na
segunda ocorrência consecutiva) foi **rejeitado**. Em 1500 frames
sem input os 25 checkpoints coincidiram, e no menu os 17 checkpoints
e contagens de CPU também coincidiram, mas o core ficou cerca de
0,3 ms/frame mais lento nas janelas estáveis do Battle Menu (900:
203,16 → 203,46 ms; 960: 215,48 → 215,78 ms; 1020:
220,81 → 221,11 ms). O fixture sozinho ganhou cerca de 1,4 ms de
GPU2D, insuficiente para justificar a regressão no jogo priorizado.

O mesmo fixture expôs milhões de branches `B .` ociosas por janela
em ambos os CPUs. A candidata seguinte agrupa somente o par de
branches ARM incondicionais para o próprio endereço, com ambos os
CPUs ativos, quantum zero e pipeline validado em RAM direta. A
contagem de inícios de instruções antes do próximo evento mantém
os tempos de 3 ciclos ARM9 e 6 ciclos globais ARM7; uma instrução
iniciada antes do evento pode terminar depois, assim como no
scheduler escalar. Não altera o estado das CPUs, não atravessa
nenhum evento, não acelera o relógio DS e não pula frames.

| Fixture, PROFILE L2 | Base | Candidata |
| --- | ---: | ---: |
| FPS da janela 60 | 2,00 | 10,52 |
| Core ms/frame, janela 60 | 499,56 | 94,22 |
| Core ms/frame, janela 120 | 499,56 | 94,22 |
| CT16 e ciclos nos frames 60 e 120 | referência | iguais |
| ARM9 instruções, janela 120 | 11.203.800 | 11.203.800 |
| ARM7 instruções, janela 120 | 5.601.900 | 5.601.900 |

O novo contador idleArm9Instr/idleArm7Instr distingue as instruções
equivalentes agrupadas. Não são instruções JIT; não acrescentam
amostras fictícias de PC nem de fetch. O ganho de 5,26× **é exclusivo
do fixture com as duas CPUs ociosas**, não do jogo. Testes portáteis
comparam a aritmética com o scheduler escalar e comparam os registradores,
pipeline, instruções e eventos de dois frames completos.

A comparação em Advance Wars com a candidata idle-pair foi concluída
no mesmo perfil L2, com VU1 self-test aprovado em todas as execuções:

| Cenário | Checkpoints iguais (CT16/ciclos/CPU) | FPS acumulado base → candidata |
| --- | ---: | ---: |
| Sem input, 1500 frames | 25/25 | 8,32 → 8,34 |
| Battle Menu, 1020 frames | 17/17 | 6,33 → 6,35 |

Nos dois cenários, idleArm9Instr e idleArm7Instr ficaram zerados.
As pequenas diferenças de tempo (por exemplo, 220,81 → 220,44
ms/frame no core do menu, janela 1020) não demonstram aceleração
por batching; podem refletir layout do executável ou variação da
medição. A suíte portátil PROFILE_LEVEL=2 passou, incluindo o
teste de evento que altera a instrução na RAM e confirma que o
batch para a tempo de executar o novo opcode.

Relatórios numéricos reproduzíveis, sem dumps ou capturas:
[fixture](benchmarks/2026-12-15-idle-fixture.json),
[sem input](benchmarks/2026-12-15-idle-no-input.json),
[menu](benchmarks/2026-12-15-idle-menu.json).
O exportador `tools/export_native_benchmark.py` usa uma lista
explícita de campos permitidos; não publica logs brutos nem caminhos
privados. A validação física do PS2 continua pendente.

### Gate de carga e builds incrementais

Além de `--require-matching-checkpoints`, o runner aceita agora
`--require-equivalent-workload` com baseline e variantes PROFILE.
Exige cobertura completa de checkpoints, janelas de perfil (após
`--measure-from`) e contagens ARM9/ARM7 idênticas em cada rodada e
entre repetições. Um prefixo coincidente ou uma janela omitida não
pode aprovar a comparação. Release/Debug continuam comparáveis
por CT16/ciclos, sem exigir os contadores indisponíveis nessas builds.

O Makefile PS2 passa a usar dependências de headers (`-MMD -MP`) e
dois stamps: opções de compilação/link e revisão/estado do código.
Alternar PROFILE, nível, VU1, quantum ou modo de apresentação não
reutiliza objetos incompatíveis; mudar apenas a revisão recompila
o banner. Os testes de Makefile usam um compilador simulado para
verificar a invalidação, e a CI compila os ELFs reais. O estado dirty
continua relacionado aos arquivos rastreados pelo Git. O relatório
da build local deve ser associado ao hash do ELF e ao diff testado,
não apenas ao banner: antes desta correção, builds incrementais
podiam manter a revisão antiga no binário.

### Otimização de fade do engine A (com proteção de captura)

O scheduler síncrono informa ao GPU2D A quando nenhuma captura está
ativa ou pode começar na linha 0. Com modo text e MASTER_BRIGHT de
16, a tela é constante, e com display mode 0 a linha também pode ser
determinada sem compor tiles/OBJ. Não se aplica ao FIFO, a modos
affine, à captura pendente/ativa nem a 3D threaded. O caminho de
captura continua produzindo a linha bruta antes de MASTER_BRIGHT.

Dois novos cenários originais do gerador `make_ps2_test_rom.py`
validam o caso de fade e a captura da mesma cena durante o fade.
`--scenario fade-a`: CT16 A7039DC5 / E4EF2DC5.
`--scenario capture-a`: a imagem bruta é capturada em VRAM D,
depois exibida pelo modo VRAM, CT16 809CADC5 / E4EF2DC5.
Ambos foram executados em 120 frames no PCSX2 com gate de hashes,
ciclos, instruções e VU1. O fixture de fade manteve a contagem de
CPU e os dois checkpoints, com GPU2D A 45,04 → 0,55 ms/frame e
10,51 → 19,76 FPS na janela 60. O fixture de captura preservou a
imagem e não mostrou ganho geral (14,88 → 14,87 FPS acumulados).

| Cenário real, L2 | Base | Candidata |
| --- | ---: | ---: |
| Battle Menu, janela 600, GPU2D A ms | 26,27 | 23,42 |
| Battle Menu, janela 600, core ms | 196,55 | 194,32 |
| Sem input, janela 1380, GPU2D A ms | 28,02 | 26,60 |
| Sem input, janela 1380, core ms | 157,51 | 156,85 |
| Battle Menu, janela 1020, core ms | 220,44 | 220,46 |

17/17 checkpoints no menu e 25/25 sem input: CT16, ciclos e
contagens ARM9/ARM7 iguais em todas as janelas, VU1 aprovada.
O ganho específico de fade não é um aumento geral de FPS; as
janelas estáveis do menu ficaram praticamente iguais. O fixture
de texto sem fade também manteve as duas referências.

A tentativa separada de copiar grupos 3D na composição foi
**rejeitada**: nos frames 900/960/1020, core 202,76/215,08/220,44
→ 204,57/217,02/222,22 ms. Os checkpoints de imagem coincidiram,
mas houve diferença de contagem ARM9 na janela 780; as três janelas
estáveis acima têm carga equivalente. Essa candidata não foi
publicada como código. Os relatórios preservam o SHA256 do ELF
testado (não de BIOS/ROM) para distinguir builds locais com banner
histórico. O novo Makefile compilou um ELF R5900 real e uma
reexecução idêntica não precisou recompilar nem relinkar.

Relatórios: [menu](benchmarks/2026-12-15-fade-a-menu.json),
[sem input](benchmarks/2026-12-15-fade-a-no-input.json),
[texto](benchmarks/2026-12-15-fade-a-homebrew.json),
[fade](benchmarks/2026-12-15-fixture-full-fade-a.json),
[captura](benchmarks/2026-12-15-fixture-fade-capture-a.json),
[composição rejeitada](benchmarks/2026-12-15-rejected-mixed-compose.json).

### Comparação exata de OAM por MMI (engine A/B)

O perfil mostrava uma comparação integral de 1024 bytes de OAM
a cada linha de OBJ. O memcmp do toolchain EE usa comparações de
32 bits. A candidata alinha a OAM e o snapshot a 16 bytes e usa
LQ/PXOR/POR/PCPYUD para testar 64 bytes por iteração, sem trocar
a comparação exata por checksum, sem ignorar escritas e sem
alterar as regras de buckets/OBJ-window. Caminhos desalinhados,
portáteis ou sem aprovação do self-test usam memcmp. O self-test
nativo verifica igualdade e uma mutação em cada um dos 1024
bytes; foi aprovado no PCSX2.

A variante isolada chegou a 1500 frames sem input (25/25
checkpoints, mesmas contagens de CPU, FPS acumulado 8,34 → 8,46)
e a 1020 no menu (17/17 CT16/ciclos; 16/17 janelas com instruções
iguais). Na janela 900, ARM9 teve 11 instruções a mais devido a
uma diferença de carga não explicada; o input externo por
checkpoint não garante eventos em ciclos exatos. Não usamos
essa janela como prova de aceleração. As janelas 660, 720, 960
e 1020 têm instruções iguais. No menu, core janela 960:
215,08 → 211,73 ms; janela 1020: 220,44 → 217,14 ms.

O fixture original adicional `--scenario obj` coloca um sprite
8×8 de cor independente em cada tela, além dos backgrounds.
CT16 esperados 814A0B45 / 11D16605. A/B (fade sem MMI vs
fade com MMI) em 120 frames: VU1, self-test OAM, dois hashes,
ciclos e instruções aprovados; janela 60, core 102,07 → 98,54
ms/frame, FPS 9,72 → 10,07. Os cenários de fade/captura de 120
frames também passam na build combinada.

A suíte portátil PROFILE_LEVEL=2 da versão combinada passou.
A CI be025bc (run 49682204467) ficou verde, e os três artefatos
oficiais Release, L1 e L2 foram baixados e executados no PCSX2
por 60 frames com CT16 809CADC5 / E4EF2DC5, ciclos 33.611.400,
revisão be025bca143e clean, respectivos níveis 0/1/2 e VU1
aprovada. Os testes MMI nativos não substituem validação física.

Relatórios: [OAM menu](benchmarks/2026-12-15-oam-mmi-menu.json),
[OAM sem input](benchmarks/2026-12-15-oam-mmi-no-input.json),
[fixture OBJ](benchmarks/2026-12-15-fixture-oam.json),
[combinado fade](benchmarks/2026-12-15-combined-fade.json),
[combinado captura](benchmarks/2026-12-15-combined-capture.json).

A build local combinada também foi compilada separadamente em
Release e L1 com o Makefile corrigido, em diretórios de objetos
independentes. Ambas chegaram ao frame 60 dos fixtures OBJ e
captura com os hashes de referência e VU1 aprovada; o self-test
OAM foi aprovado também nas duas variantes. PROFILE L2 validou
120 frames dos mesmos fixtures. [Resultados por variante](benchmarks/2026-12-15-combined-variants.json).

**Build combinada:** fade + OAM MMI, perfil L2, sem alterar
quantum, frameskip, VU1 ou velocidade do DS. Chegou a 1500
frames sem input (25/25 CT16/ciclos/CPU) e a 1020 no menu
(17/17 CT16/ciclos; 16/17 janelas com CPU equivalente;
diferença de 19 instruções ARM9 na janela 780, excluída da
comparação). As janelas estáveis após 840 passam integralmente
no gate de carga. Input por teclado do host não é sincronizado
ao ciclo do DS.

| Janela, cenário | Core ms base → combinada | FPS base → combinada |
| --- | --- | --- |
| 600, menu/transição | 196,55 → 191,74 | 5,07 → 5,19 |
| 900, menu | 202,76 → 199,46 | 4,91 → 4,99 |
| 960, menu | 215,08 → 212,10 | 4,63 → 4,70 |
| 1020, menu | 220,44 → 216,94 | 4,52 → 4,59 |
| 1380, sem input | 157,51 → 153,33 | 6,31 → 6,49 |
| 1500, sem input | 137,93 → 134,48 | 7,21 → 7,39 |

FPS acumulado: menu 6,35 → 6,42; sem input 8,34 → 8,46.
São observações de uma execução A/B com o mesmo perfil
e checkpoints, não medidas estatísticas nem hardware real.
A confirmação física continua pendente. [Menu combinado](benchmarks/2026-12-15-combined-menu.json)
e [sem input combinado](benchmarks/2026-12-15-combined-no-input.json).

### Span indexado 4 bpp — modulação opaca (perfil L2)

Baseline: `59b04c719dc0` (fade + OAM MMI), mesmas configurações do
PCSX2 e workload privado, sem frameskip, overclock ou alteração de
velocidade do DS. Candidato construído localmente, estado dirty,
VU1 self-test aprovado. A especialização só é usada para texturas
e paletas contíguas em um banco, RGB plano, ST linear, alpha 63,
modulação, AA desativado e comparação estrita de profundidade.
Os demais casos continuam no rasterizador original.

- Renderizador de referência: 37 frames completos, 1.177.156 pixels
  variados; cores, profundidade e atributos da camada frontal iguais.
- Sem input: 25/25 checkpoints CT16/ciclos e 25/25 janelas CPU
  iguais. Contador novo: 35.938 spans, 5.535.170 pixels candidatos.
- Battle Menu: 17/17 checkpoints CT16/ciclos. O caminho especializado
  não foi acionado. Janelas 780 (+19) e 900 (+11) tiveram contagem ARM9
  diferente; as comparações de tempo excluem essas janelas. Não atribuir
  ganho no menu a essa otimização.
- Fixture OBJ em Release e L2: 120 frames com CT16 814A0B45 / 11D16605
  e VU1 qualificado.

| Janela sem input | GPU3D ms/frame base → candidato | FPS base → candidato |
| --- | --- | --- |
| 900 | 9,35 → 3,59 | 9,30 → 9,68 |
| 1020 | 7,53 → 3,49 | 10,12 → 10,62 |
| 1200 | 8,90 → 4,82 | 8,82 → 9,17 |
| 1440 | 37,18 → 12,58 | 7,53 → 9,22 |
| 1500 | 37,54 → 12,88 | 7,39 → 9,01 |

FPS acumulado sem input: 8,46 → 8,67; no menu: 6,42 → 6,42.
São observações de uma execução A/B, não medidas estatísticas ou
de hardware físico. Os contadores de amostragem de textura no span
contam leituras reais de índices; não são diretamente comparáveis
ao cache de texels do caminho genérico.

O parser nativo agora preserva métricas 3D numéricas por checkpoint,
incluindo textura 4/8 bpp, custo das fases e uso do span; as exportações
públicas usam uma allowlist, nunca logs, caminhos ou dados de BIOS/ROM.
[Relatório sem input](benchmarks/2026-12-15-indexed-span-no-input.json)
e [relatório menu](benchmarks/2026-12-15-indexed-span-menu.json).

**Novo fixture original de 3D:** `python3 tools/make_ps2_3d_test_rom.py game.nds`
gera um quad texturizado com paleta própria, sem BIOS, imagem de
boot comercial ou dados de jogos. O programa reapresenta o quad
a cada V-blank. A/B nativo 120 frames com CT16 E1B69F61 / F30D5DC5
(observados no baseline, não calculados por referência independente),
ciclos e CPU iguais, VU1 aprovado. Janela 120: GPU3D 31,23 → 13,15
ms/frame, FPS 5,58 → 6,21, 8.640 spans e 1.658.880 pixels.
[Relatório do fixture](benchmarks/2026-12-15-indexed-span-fixture.json).

### Lote — extensão dos spans indexados opacos (2/4/8 bpp)

Baseline oficial `6770cc898f0e` (CI 49690376922), candidata
`89fbbaf06770` (CI 49708608817, ELF com banner do merge de teste `0ed2cc08b2d1`), PCSX2 Qt 2.8.2,
perfil L2, Instant VU1 desligado, clock nominal e sem frameskip.
O novo caminho estende os spans indexados para 2/8 bpp,
antialiasing, depth-equal e modos decal/toon/highlight. Conserva o
caminho qualificado de 4 bpp sem AA e os fallbacks para VRAM/paleta
não contígua, perspectiva, iluminação variável e translucidez.
O cache de cor usa tags completos para colisões de índices de 8 bpp.

A suíte portátil compara 73 frames completos (2.222.340 pixels
variados), incluindo camada de AA de trás, profundidade, atributos e
stencil. Todos os testes passaram. O fixture original foi parametrizado
com 18 combinações de formato, AA e modo de shading; o caso padrão
continua binariamente idêntico. O CI executa build e teste portátil
em paralelo, mas o bundle final exige ambos os gates. Foi corrigida
uma incompatibilidade entre unsigned int e uint32_t no toolchain R5900.

Os três fixtures nativos de 120 frames passaram com VU1 aprovado,
2/2 checkpoints CT16/ciclos e 2/2 janelas de CPU iguais por cenário.
A tabela mostra a última janela do L2 em ambas revisões. O fixture
toon usa a tabela inicial; a suíte portátil exercita cores de toon
variadas e highlight.

| Fixture | GPU3D ms/f base → candidata | FPS base → candidata |
| --- | --- | --- |
| 2 bpp toon | 29,17 → 17,30 | 5,65 → 6,05 |
| 4 bpp AA | 33,44 → 20,48 | 5,51 → 5,94 |
| 8 bpp AA decal | 34,20 → 20,03 | 5,49 → 5,96 |

O caminho estendido executou 8.640 spans e 1.658.880 pixels
candidatos na janela final de cada fixture. São observações de um
A/B por cenário, não desempenho físico nem ganho universal do core.
Relatórios: [2bpp toon](benchmarks/2026-12-16-indexed-2bpp-toon.json),
[4bpp AA](benchmarks/2026-12-16-indexed-4bpp-aa.json) e
[8bpp AA decal](benchmarks/2026-12-16-indexed-8bpp-aa-decal.json).

A ROM pessoal de regressão, sem input, atingiu 1500 frames em
ambas as revisões: 25/25 CT16/ciclos e 25/25 janelas ARM9/ARM7
iguais; VU1 aprovado. Desconsiderando as primeiras seis janelas
(até frame 360), a média dos 19 coreMs foi 99,37 → 99,49 ms/f
(+0,12%). Na janela 1500: 9,01 → 8,95 FPS, GPU3D 12,87 →
13,65 ms/f. FPS acumulado (incluindo introdução): 8,67 → 8,66.
O caminho estendido não foi acionado neste workload; 35.938
spans foram tratados pelo caminho antigo, e 13.599 rejeições de
elegibilidade foram classificadas como perspectiva. Não alegar
ganho no jogo; há custo adicional observado no caminho anterior
em L2, a medir em repetições e L1. A execução do Battle Menu com a
candidata e hardware físico permanecem pendentes.
[Relatório sem input](benchmarks/2026-12-16-indexed-extension-no-input.json).

Release e Profile L1 da candidata também passaram no fixture de
4 bpp + AA por 60 frames, CT16 E1B69F61 / F30D5DC5, VU1 aprovado.

### Lote — perspectiva indexada exata

Baseline master `66af19e1f1fc` (ELF `0ed2cc08b2d1`), candidata
`4a7bab45a6e1` (CI 49830425103, banner ELF de merge de teste
`f174d5913b9e`). PCSX2 Qt 2.8.2, clock nominal,
Instant VU1 desligado, sem frameskip. O passo de perspectiva de 8 bits
atualiza o resto em vez de calcular a divisão a cada pixel. O caminho
direto é habilitado apenas para spans opacos indexados de 2/4/8 bpp,
cor plana, textura/paleta contígua, W positivo de até 16 bits e extensão
de até 256; demais condições continuam no caminho geral. O caminho
4 bpp linear original precede a classificação da extensão.

Testes portáteis: 109 frames completos e 3.270.750 pixels variados,
incluindo 77.322 spans de perspectiva especializados, mais testes
matemáticos exatos de quociente/interpolação. Em dois fixtures sintéticos
de 120 frames, ambas revisões passaram o autoteste VU1, 2/2 hashes
CT16/ciclos e 2/2 janelas ARM9/ARM7 por cenário. Médias das duas janelas
L2 (FPS da janela final):

| Fixture | GPU3D ms/f base → candidata | Core ms/f base → candidata | FPS final |
| --- | --- | --- | --- |
| Perspectiva Z | 37,79 → 24,13 (-36,1%) | 184,99 → 171,56 | 5,38 → 5,80 |
| Perspectiva W + AA | 42,93 → 28,81 (-32,9%) | 190,21 → 176,27 | 5,23 → 5,65 |

Nas janelas finais, ambos acionaram 10.620 spans de perspectiva,
com 1.779.180 e 1.791.060 pixels candidatos, respectivamente.
Os limiares explícitos usados no relatório foram 2% de regressão
máxima no core e 0% na GPU3D; ambos passaram. Os dois resultados
são observações PCSX2, não ganhos garantidos no console físico.
[Fixture Z](benchmarks/2026-12-16-perspective-z.json) ·
[Fixture W + AA](benchmarks/2026-12-16-perspective-w.json).

#### Bateria sequencial de regressão

```sh
python3 tools/pcsx2_suite.py \
  --pcsx2 /caminho/pcsx2-qt --ps2-bios /dados/ps2-bios.bin \
  --workload /dados/noods --baseline /builds/base \
  --candidate /builds/candidato --out ./native-suite-01
```

O padrão executa nove homebrews originais (2bpp toon, 4bpp AA,
8bpp AA decal, perspectiva Z, perspectiva W/AA, texto com janela, ARM9
em HALT, ARM7 em HALT e cópia condicional), 120 frames cada, em Level 2.
Os quatro fixtures 2D/espera/cópia também exigem os hashes CT16
calculados independentemente pelo gerador. Os fixtures são gerados em diretórios temporários
privados utilizando os dumps pessoais já disponíveis, sem save inicial.
A bateria exige VU1, CT16/ciclos e contagens de CPU equivalentes,
continua após uma falha de cenário e retorna erro se qualquer um falhar.
`--case` seleciona casos e permite acrescentar `personal-no-input`
(1500 frames) ou `personal-battle-menu` (1020 frames; script de
Advance Wars Dual Strike, requer display isolado e `--no-xvfb`).
`--variants level1 level2` e `--repeat 2` permitem mais cobertura.

Para decidir se os tempos de um A/B são aceitáveis, o exportador e a
bateria oferecem `--max-core-regression-pct`, `--max-gpu3d-regression-pct`,
`--max-gpu2d-a-regression-pct` e `--max-gpu2d-b-regression-pct`.
Na bateria, a média das medianas por janela é calculada sobre todos os
repeats de cada variante, com equivalência exigida também entre repeats.
O limite GPU3D aplica-se apenas aos cinco fixtures 3D e aos casos pessoais
(os quatro fixtures 2D/espera/cópia não executam GPU3D).
O resultado JSON inclui o gate e o processo retorna erro em regressão,
comparação incompleta, perfis diferentes, VU1 não qualificado ou métrica
ausente/zero no baseline. O limiar é escolhido explicitamente pelo
operador (nenhum limiar implícito); não usar tempos do PCSX2 como
medida de hardware real. Os resultados do runner e as entradas
permanecem privados; versionar somente o JSON sanitizado.

#### ROM pessoal — sequência sem input (1500 frames)

Ambas as revisões alcançaram 1500 frames com VU1 aprovado, 25/25
checkpoints CT16/ciclos e 25/25 janelas ARM9/ARM7 iguais. Descartadas
as seis janelas até frame 360 da análise de tempo:
core médio 99,49 → 98,40 ms/f (-1,09%); GPU3D 4,86 → 3,90 ms/f
(-19,69%). Nas janelas com frame final de 1020 a 1500, a média
GPU3D foi 9,24 → 7,22 ms/f (-21,90%). A candidata processou
13.483 spans de perspectiva e 1.880.819 pixels candidatos; as
coberturas ARM9/ARM7 e contadores de fallback do dynarec não mudaram.
FPS final 8,95 → 8,95; não há ganho universal de FPS e o objetivo de
velocidade nativa (~60 FPS) segue aberto. A comparação passou os
limiares do gate de core (2%) e GPU3D (0%).
[Relatório sem input](benchmarks/2026-12-16-perspective-no-input.json).

As novas métricas sanitizadas também expõem fases estimadas de
GPU2D A/B, contagens de composição/texturas/sprites, cobertura JIT,
misses de compilação e fallbacks por orçamento. O perfil de menu
da baseline (11 janelas após frame 360) indica custo estimado de
tiles/texto de cerca de 25,3 ms/f somando os dois motores; composição
cerca de 14,5 ms/f; ARM9, em média, ~15.197 fallbacks por orçamento
por janela. Essas estimativas de amostragem não devem ser somadas
a tempos de outras categorias sem verificar sobreposição. Próximos
alvos: tiles/composição 2D e custo de prefixos/limites de eventos
ARM9, preservando a precisão.

#### Regressão de menu encontrada na primeira candidata

A sequência com entradas externas alcançou 1020 frames nas duas
revisões, 17/17 checkpoints CT16/ciclos e trabalho ARM9/ARM7 equivalente
nas 11 janelas medidas. Entretanto, a GPU3D média aumentou de
12,71 para 13,42 ms/f (+5,61%) e o core de 138,66 para 139,46
ms/f (+0,57%). O gate GPU3D rejeitou a primeira candidata.
Os trechos de 8bpp linear (600–780) sofreram aumento consistente
de custo; não atribuir ganho de FPS no menu à primeira implementação.
O relatório dessa regressão é preservado para comparação:
[Menu de batalha — primeira candidata](benchmarks/2026-12-16-perspective-battle-menu.json).

A revisão seguinte seleciona a interpolação linear ou de perspectiva
uma vez por span, com duas especializações por constante do mesmo shader,
eliminando os ramos de interpolação por pixel do caminho linear.
A suíte diferencial de 109 frames voltou a passar; a qualificação nativa
da revisão seguinte é documentada separadamente.

A execução real da bateria (`--case perspective-z --variants level2`)
também passou na primeira candidata: dois boots independentes, 120
frames por lado, VU1 e gates de checkpoints/trabalho aprovados. O
teste unitário da bateria cobre a continuidade após falha, geração de
fixtures em diretório temporário e limpeza dos dados privados; os
demais cenários foram executados diretamente pelo runner nativo.

#### Segunda candidata — correção do caminho linear

Revisão `e55bc4aedb43` (CI 49832148226 verde, banner ELF de merge de
teste `634142b24a4e`). A mesma sequência Battle Menu atingiu 1020
frames, 17/17 CT16/ciclos iguais e 11/11 janelas de CPU medidas
equivalentes. GPU3D média 12,71 → 12,41 ms/f (-2,35%), core
138,66 → 138,42 ms/f (-0,18%). FPS final 5,05 → 5,05.
Nos quatro trechos lineares (600–780), o custo regressivo da primeira
candidata foi removido: 12,77 → 12,72, 17,81 → 17,75,
17,83 → 17,72 e 6,83 → 6,80 ms/f. Há pequenas variações positivas
nos frames 960/1020, mas a média completa passou ambos os gates.
[Menu de batalha — correção](benchmarks/2026-12-16-perspective-split-battle-menu.json).

Na segunda candidata, os dois fixtures novamente alcançaram 120 frames,
VU1 aprovado, 2/2 hashes/ciclos e janelas ARM9/ARM7 iguais em cada.
Médias das janelas L2:

| Fixture | GPU3D ms/f base → revisão corrigida | Core ms/f base → revisão corrigida |
| --- | --- | --- |
| Perspectiva Z | 37,79 → 23,00 (-39,15%) | 184,99 → 170,41 |
| Perspectiva W + AA | 42,93 → 27,26 (-36,51%) | 190,21 → 174,73 |

Gates de core e GPU3D aprovados em ambos.
[Z corrigido](benchmarks/2026-12-16-perspective-split-z.json) ·
[W + AA corrigido](benchmarks/2026-12-16-perspective-split-w.json).

A segunda candidata também repetiu a sessão pessoal sem input de 1500
frames, VU1 aprovado, com os 25/25 checkpoints CT16/ciclos e 25/25
janelas ARM9/ARM7 iguais à baseline. Após frame 360:
core 99,49 → 98,29 ms/f (-1,21%); GPU3D 4,86 → 3,82 ms/f
(-21,42%). FPS final 8,95 → 8,95. A correção preservou os 13.483
spans de perspectiva e 1.880.819 pixels candidatos. Ambos os gates
passaram. [Regressão longa corrigida](benchmarks/2026-12-16-perspective-split-no-input.json).

Release e Level 1 da revisão corrigida também atingiram 60 frames no
fixture W + AA, VU1 aprovado, CT16 AAB3FC0A / F30D5DC5 e ciclos
33.611.400 em ambas, iguais ao Level 2. Os quatro ELFs e testes
portáteis foram aprovados na CI 49832148226. A saída de áudio do
anfitrião é nula nesse preset, portanto não concluir ausência de
underruns ou qualidade de áudio física a partir desses testes.

### Lote seguinte — janela 2D e espera assimétrica ARM

Base de código: master `4f92b9a42f7c` (CI 49834046301 verde), ELF
`634142b24a4e` já qualificado. O scheduler agrupa os slots exatos de
uma CPU que está em um B . ARM incondicional em RAM ordinária, quando
a outra está parada. Não lê a pipeline da CPU parada, não altera seu
prazo, e não atravessa eventos que possam despertá-la. Com as duas CPUs
ativas, continuam necessárias as duas branches e as checagens de fetch.
A composição por grupos de quatro pixels em modos 0/1 sem 3D reconhece
as quatro máscaras de efeito da janela: todas desligadas, todas ligadas
ou mistas; máscaras mistas preservam a composição individual.
Testes portáveis cobrem as 16 combinações de máscara, os dois possíveis
HALT, pipeline parada não válida, wake por tarefa e equivalência de
registradores/contagem/estado com a execução escalar.

Três fixtures homebrew originais gerados por `make_ps2_test_rom.py`:
`--scenario window` (CT16 AB8485C5/A53967C5),
`--scenario halt9` e `--scenario halt7` (ambos 809CADC5/E4EF2DC5).
Cada um é executado por 120 frames em L2; o teste de hash é calculado
sem usar o renderer do emulador. Os HALT não equivalem à carga normal
de um jogo: medem o caso específico de espera assimétrica.

#### Cache de texto ampliado rejeitado

A primeira candidata `2458d6710bb1` (CI 49845052268 verde, ELF
`b49585af8d2e`) incluiu um cache de quatro linhas de tiles opacos.
No fixture de janela, core 84,30 → 82,15 ms/f; nos casos HALT ARM9
e HALT ARM7, core 228,58 → 94,38 e 334,15 → 94,37 ms/f.
Os três atingiram 120 frames com hashes/ciclos e contagens ARM iguais
e VU1 aprovado. Porém, no Battle Menu, a média de 11 janelas após
frame 360 aumentou GPU2D A 22,38 → 23,02 ms/f (+2,88%) e GPU2D B
22,94 → 23,73 ms/f (+3,40%); core 138,42 → 139,84 (+1,03%).
Os 17 checkpoints e janelas CPU coincidiram, mas os dois gates GPU2D
de 2% reprovaram. A ampliação do cache foi revertida em
`2ac578f2403d` antes da qualificação final.
[Relatório da regressão](benchmarks/2026-12-16-window-idle-cache-rejected-menu.json).

A mesma primeira candidata também atingiu 1500 frames sem input:
25/25 checkpoints e janelas CPU iguais, VU1 aprovado. Após frame 360,
core 98,29 → 99,10 ms/f (+0,82%), GPU2D A 14,68 → 14,78 (+0,64%),
GPU2D B 8,54 → 9,11 (+6,71%) e GPU3D 3,82 → 3,96 (+3,61%).
A comparação rejeitou a regressão de B e GPU3D nos limites de 2%.
[Relatório sem input da regressão](benchmarks/2026-12-16-window-idle-cache-rejected-no-input.json).

#### Segunda candidata — cache original, composição e scheduler mantidos

Revisão `2ac578f2403d` (CI 49846097794 verde, banner ELF
`226fbdf99c24`, quatro ELFs, testes portáveis e bundle). Todos os três novos homebrews passaram em uma
bateria A/B real, 120 frames por lado, VU1 obrigatório, CT16/ciclos
e contagens ARM9/ARM7 idênticos em cada checkpoint. Limites de 2%
para core e cada GPU2D. Médias das duas janelas L2:

| Fixture | Core ms/f anterior → corrigida | GPU2D A ms/f anterior → corrigida | GPU2D B ms/f anterior → corrigida |
| --- | --- | --- | --- |
| Texto/janela | 84,30 → 81,24 (-3,63%) | 39,93 → 38,44 | 39,35 → 37,82 |
| ARM9 HALT | 228,58 → 94,12 (-58,82%) | 44,94 → 44,93 | 44,35 → 44,33 |
| ARM7 HALT | 334,15 → 94,11 (-71,84%) | 44,93 → 44,94 | 44,33 → 44,34 |

[Janela](benchmarks/2026-12-16-window-idle-corrected-window.json) ·
[HALT ARM9](benchmarks/2026-12-16-window-idle-corrected-halt9.json) ·
[HALT ARM7](benchmarks/2026-12-16-window-idle-corrected-halt7.json).
O gate da bateria foi executado de verdade para os três cenários,
incluindo o escopo GPU3D não aplicável. A funcionalidade de agregação
por repeats, falha de qualificação e continuidade após reprovação
foi coberta por testes unitários. 34 testes Python passaram, além
da suíte portátil C++.

A versão corrigida também passou no Battle Menu: 1020 frames, VU1
aprovado, 17/17 checkpoints CT16/ciclos, 17/17 janelas ARM9/ARM7
equivalentes. Após frame 360, core 138,42 → 138,60 ms/f (+0,13%),
GPU2D A 22,38 → 22,46 (+0,34%), GPU2D B 22,94 → 23,06 (+0,52%),
GPU3D 12,41 → 12,40 (-0,10%). Os quatro gates de 2% passaram,
sem alegar ganho de FPS no jogo pela diferença diminuta
(última janela: 5,05 → 5,04 FPS).
[Menu corrigido](benchmarks/2026-12-16-window-idle-corrected-menu.json).

A segunda candidata atingiu 1500 frames sem input, VU1 aprovado, 25/25
CT16/ciclos e 25/25 janelas ARM9/ARM7 iguais. Após frame 360:
core 98,29 → 98,41 ms/f (+0,12%), GPU2D A 14,68 → 14,69 (+0,04%),
GPU2D B 8,54 → 8,54 (+0,08%), GPU3D 3,82 → 3,95 (+3,51%).
A variação de GPU3D foi 0,13 ms/f na média, e 0,81/0,83 ms/f nas
janelas finais 1440/1500, embora a contagem de polígonos e pixels
amostrados coincida. Última janela: 8,95 → 8,89 FPS.
Portanto **o gate original de GPU3D (2%) ainda reprova**; não atribuir
ganho de desempenho ao jogo. [Relatório longo corrigido](benchmarks/2026-12-16-window-idle-corrected-no-input.json).

Release e Level 1 chegaram a 60 frames no fixture de janela com VU1
aprovado, CT16 AB8485C5/A53967C5 e ciclos 33.611.400, iguais a L2.
A candidata de runtime permanece na branch `lab/window-idle-text`
(PR de validação 6); não entrou na master. Publicar apenas os
geradores de fixtures, os testes das ferramentas, os gates de
regressão e os relatórios. Próximo passo: isolar o scheduler e a
composição em builds independentes; investigar layout/cache de
instruções EE e o custo GPU3D, sem assumir a causa a partir do perfil.
O preset permanece sem frameskip/speedhacks; áudio de saída nulo e
hardware real ainda não qualificado.

### Isolamento das mudanças de runtime e layout do ELF

Referência: master `1e138d4a3737`, CI 49848795702 verde.
Um novo L2 (banner `1e138d4a3737`) reproduziu exatamente a sessão
pessoal de 1500 frames do ELF de referência `634142b24a4e`:
25/25 CT16/ciclos e janelas CPU, VU1 aprovado, médias core 98,287,
GPU2D A 14,682, GPU2D B 8,536 e GPU3D 3,818 ms/f nas 19 janelas
após frame 360, sem mudança nos quatro tempos. [Repetição da baseline](benchmarks/2026-12-16-isolation-master-long.json).

O novo `tools/compare_ps2_elf_layout.py` usa `readelf -Ws` para
comparar funções definidas e não ambíguas de ELFs MIPS32 little-endian
não removidos de símbolos. Registra SHA256 dos ELFs, endereços, tamanhos
e resíduos de alinhamento configurável (64 bytes por padrão, não uma
simulação de I-cache). O diagnóstico exclui símbolos ambíguos e
não inclui caminhos de arquivos de entrada, ROM/BIOS ou logs.
Os 51 símbolos de GPU2D/3D/core selecionados entre as duas builds
da baseline não mudaram de posição ou tamanho.
[Layout da baseline](benchmarks/2026-12-16-isolation-master-layout.json).

Duas candidatas isoladas com CI e bundle verdes, mesmo preset e
sessão de 1500 frames, 25/25 checkpoints e janelas de CPU equivalentes:

| Candidata | Core ms/f | GPU2D A ms/f | GPU2D B ms/f | GPU3D ms/f | Gate 2% |
| --- | --- | --- | --- | --- | --- |
| Scheduler apenas (`9efc1b1c3192`, CI 49859538392) | 98,252 (-0,036%) | 14,682 (+0,004%) | 8,538 (+0,031%) | 3,819 (+0,014%) | aprovado |
| Janela apenas (`27dd8f81a4d5`, CI 49859528900) | 98,405 (+0,119%) | 14,688 (+0,047%) | 8,535 (-0,006%) | 3,958 (+3,666%) | reprovado |

[Scheduler longo](benchmarks/2026-12-16-isolation-idle-only-long.json) ·
[Janela longa](benchmarks/2026-12-16-isolation-window-only-long.json).

O scheduler isolado deslocou 26 de 28 símbolos GPU3D comparáveis em
160 bytes, sem alterar tamanhos. O runtime de janelas sozinho alterou
a posição de todos os 28 símbolos e aumentou o tamanho de
`Gpu3DRenderer::drawPolygon` em 200 bytes, embora o código-fonte 3D
não tenha sido modificado. Isto é evidência de alteração do resultado
do LTO, não prova de um mecanismo específico de cache.
[Layout scheduler](benchmarks/2026-12-16-isolation-idle-only-layout.json) ·
[Layout janela](benchmarks/2026-12-16-isolation-window-only-layout.json).
O exportador passou a incluir o maior delta absoluto e percentual
de janela por métrica, sem mudar a decisão do gate de média. A janela
com tempo zero na baseline não possui percentual definido.

A terceira candidata `32cee27ed892`, CI 49861156105, mantém o
scheduler e otimiza apenas grupos de quatro pixels com a máscara
de efeitos completamente desligada; janelas com quaisquer efeitos
habilitados preservam o caminho escalar anterior. O layout mostra
`drawPolygon` com o mesmo tamanho que a baseline, deslocado
296 bytes. [Layout conservador](benchmarks/2026-12-16-isolation-masked-layout.json).

A candidata conservadora foi aprovada no teste pessoal de 1500 frames:
25/25 checkpoints CT16/ciclos, 25/25 janelas CPU iguais, VU1 aprovado.
Após 360, core 98,287 → 98,285 ms/f (-0,003%), GPU2D A 14,682 →
14,672 (-0,065%), GPU2D B 8,536 → 8,533 (-0,031%) e GPU3D 3,818 →
3,818 (-0,014%). Os quatro gates de 2% passaram.
[Relatório longo conservador](benchmarks/2026-12-16-isolation-masked-long.json).

No Battle Menu, a mesma candidata conservadora (banner ELF `2b989606a7b4`)
atingiu 1020 frames, VU1 aprovado, 17/17 CT16/ciclos e 17/17 janelas CPU
iguais. A referência de menu é o ELF `634142b24a4e` da mesma
base de runtime (repetição de 1500 frames e posições dos símbolos
reproduzidas na master atual). Após 360, core 138,416 → 138,427
(+0,008%), GPU2D A 22,379 → 22,370 (-0,041%), GPU2D B 22,945 →
22,945 (+0,004%), GPU3D 12,409 → 12,405 (-0,037%). Todos os gates
passaram; não alegar aumento de FPS nesse jogo.
[Menu conservador](benchmarks/2026-12-16-isolation-masked-menu.json).

Homebrews finais de 120 frames (L2, VU1 e hashes independentes),
comparados com as baselines sanitizadas de `634142b24a4e` da bateria
anterior; esses resultados retêm os hashes dos ELFs reais, não são
novos boots de referência. Todos os checkpoints CT16/ciclos e contagens
ARM coincidem, gates de core e GPU2D A/B de 2% aprovados:

| Fixture | Core anterior → conservador (ms/f) | Redução |
| --- | ---: | ---: |
| Janela | 84,30 → 81,70 | 3,08% |
| ARM9 HALT | 228,58 → 93,87 | 58,93% |
| ARM7 HALT | 334,15 → 93,86 | 71,91% |

[Janela](benchmarks/2026-12-16-isolation-masked-window.json) ·
[HALT ARM9](benchmarks/2026-12-16-isolation-masked-halt9.json) ·
[HALT ARM7](benchmarks/2026-12-16-isolation-masked-halt7.json).
Release/L1 alcançaram frame 60 no fixture de janela com CT16
AB8485C5/A53967C5, ciclos 33.611.400 e VU1 aprovado.
A candidata conservadora passou na suíte portátil e nos quatro
builds/bundle da CI 49861156105. A execução pessoal longa também
preservou o FPS da última janela (8,95 → 8,95); a meta de velocidade
nativa permanece aberta, assim como a validação no console físico.

O novo fixture original `conditional-copy` verifica transferências
condicionais LDMIA/STMIA com writeback, condição falsa e 64 palavras
em RAM. Teste nativo L2 de 120 frames com baselines e candidata
executadas nesta sessão: 2/2 checkpoints CT16/ciclos e janelas CPU
iguais, VU1 aprovado, core 361,925 → 361,685 ms/f (-0,066%),
GPU2D A -0,245%, GPU2D B -0,316%; gate aprovado. O fixture expõe
36.031 e 37.921 fallbacks de orçamento ARM9 nas duas janelas da
referência. O controle negativo `conditional-copy-fail` altera um
registrador de origem e confirmou a assinatura de falha esperada
9AFEDDC5/E4EF2DC5 ao frame 60; VU1 aprovado.
[Relatório de cópia](benchmarks/2026-12-16-isolation-masked-conditional-copy.json) ·
[Controle negativo](benchmarks/2026-12-16-isolation-conditional-copy-fail.json).
A suíte portátil atual teve 39 testes aprovados. O scheduler
assimétrico e os grupos de janela conservadores foram aceitos para
master; a variante completa de janela permanece rejeitada.
