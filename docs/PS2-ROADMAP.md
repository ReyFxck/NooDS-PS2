# NooDS-PS2 — lista mestre de 100 tarefas

Reconstrução da lista anterior de 100 tarefas, preservando os intervalos e as
áreas originais. A redação item a item foi atualizada a partir da árvore de
código e dos logs disponíveis; não é uma transcrição literal do chat anterior.

**Objetivo imediato:** intro/cutscenes 2D estáveis, avançando rumo à velocidade
nativa de aproximadamente 60 FPS. Não alterar a velocidade interna do DS,
pular quadros ou reduzir a qualidade para aparentar um ganho. Manter o modo
preciso de agendamento. Retomar melhorias 3D somente quando os perfis
mostrarem ganho verificável; VU e qualidade seguem sem mudanças.

**Legenda:** I = implementado no código (não significa que toda a área esteja
completa nem que o ganho no PS2 tenha sido medido); P = parcial/em evolução;
F = falta trabalho ou comprovação; A = adiado por prioridade. Os status são
uma avaliação conservadora da árvore, não uma porcentagem de conclusão.

## ARM9 dynarec — 1–14

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 1 | Backend R5900, emissão e execução de blocos ARM | I |
| 2 | Cobertura ALU ARM, shifts e flags NZCV | P |
| 3 | Cobertura Thumb, branches e mudanças ARM/Thumb | P |
| 4 | Loads/stores, alinhamento e efeitos de memória | P |
| 5 | Transferências múltiplas, operações DSP e instruções de sistema | P |
| 6 | Prefixos nativos com orçamento de ciclos e retomada | I |
| 7 | Polling RAM, TST/TEQ/CMP/CMN/ANDS e branches condicionais | I |
| 8 | Loops de contagem e preenchimento/cópia com limites exatos | I |
| 9 | Espera de mailbox, manutenção de cache e polling de cartucho | I |
| 10 | Encadeamento de blocos dentro de um intervalo seguro | I |
| 11 | Mapeamentos de código, invalidação e escrita automodificável | P |
| 12 | Cache de código, admissão de variantes e recuperação de capacidade | P |
| 13 | Menos fallbacks por orçamento, compilação e execuções curtas | P |
| 14 | Validação em ROMs variadas, precisão e desempenho real | F |

## ARM7 dynarec — 15–24

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 15 | Backend ARM7/R5900 e execução ativa | I |
| 16 | ALU ARM/Thumb, shifts e flags | P |
| 17 | Polling, loops de contagem e retomada parcial | I |
| 18 | Loads/stores WRAM/main RAM e alinhamentos ARM7 | P |
| 19 | IRQ, CPSR/SPSR, registradores bancados, prefixos de interrupção | P |
| 20 | Transferências de múltiplos registradores e PC | P |
| 21 | Encadeamento e prefixos nativos dentro do prazo do ARM9 | P |
| 22 | Cache de código e política de compilação ARM7 | P |
| 23 | Reduzir custo dos caminhos de fallback e fetch | P |
| 24 | Validação longa independente de ARM7 e áudio | F |

## Core DS — 25–34

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 25 | Agendador de eventos com prazos por processador | I |
| 26 | Interleaving ARM9/ARM7 sem atravessar prazos | I |
| 27 | Otimização da busca de instrução no interpretador | I |
| 28 | Menos despachos e amostragem redundante de PCs quentes | I |
| 29 | Timers, IRQ e transições de estado | P |
| 30 | IPC, FIFO, sincronismo e loops de espera compartilhados | P |
| 31 | HALT/WFI e espera por eventos com precisão | P |
| 32 | Sincronização DMA/GPU/SPU durante os intervalos da CPU | P |
| 33 | Redução dos picos de inicialização, sem alterar o timing | P |
| 34 | Testes de equivalência da execução longa e boot | P |

## Memória/cartucho — 35–44

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 35 | ROM file-backed com cache limitado, sem carregar o arquivo inteiro | I |
| 36 | Cache de páginas de ROM e leituras sequenciais | I |
| 37 | Mapas esparsos e memória mapeada diretamente | I |
| 38 | Cache de páginas por CPU e invalidação por remapeamento | I |
| 39 | Fetch independente, pipeline e código automodificável | I |
| 40 | RAM em lote, cópias ARM e DMA sem cruzar eventos | I |
| 41 | VRAM, WRAM, TCM, aliases e regiões especiais | I |
| 42 | Menos acessos a MMIO sem perder efeitos colaterais | I |
| 43 | Orçamento de RAM, ROMs grandes e comportamento em memória baixa | I |
| 44 | Compatibilidade de saves, cartucho, streaming e SD/USB/HDD | P |

**Lote 40–44 (memória e armazenamento):** código e testes portáteis para
DMA direto de RAM/WRAM/VRAM/paleta/OAM, preenchimentos de 16/32 bits,
remapeamento por CPU/faixa com liberação de tabelas vazias, MMIO de
cartucho/FIFO/IRQ/teclas, carregamento inicial em blocos de 16 KiB e cache
de ROM limitado e adaptável (até 2 MiB). ROMs sintéticas de 200 e 512 MiB,
inicialização de binários grandes, aliases, IRQ e falhas de gravação
fazem parte dos testes. Os itens 40–43 passam a I segundo a legenda (não
uma garantia de FPS nem de compatibilidade completa). O item 44 permanece
P: caminho de save explícito, gravação periódica de dados alterados, detecção
de falhas e caminhos relativos ao dispositivo já existem; protocolos
EEPROM/FLASH completos, escrita transacional tolerante a interrupção e
validação nos dispositivos físicos/HostFS ainda são pendentes.

## GPU 2D — 45–55

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 45 | Text backgrounds 4/8bpp, ordenação e culling | I |
| 46 | Sprites, cache OAM por linha e cobertura de pixels | I |
| 47 | Tiles transparentes, cache de linhas e leitura VRAM em lote | I |
| 48 | Renderização de sprites affine/bitmap e recortes | P |
| 49 | Janelas, OBJ-window, ordem de prioridades e máscaras | P |
| 50 | Composição alpha, cache de pares e LUTs de cores | I |
| 51 | Brilho, backdrop uniforme e camadas invisíveis | I |
| 52 | Captura de display e modos de saída alternativos | P |
| 53 | BG affine/extended/large e mosaic | P |
| 54 | Uso de MMI/scratchpad onde houver ganho comprovado | P |
| 55 | Comparação pixel a pixel, testes de cenas e 60 FPS | P |

## GPU 3D/VU — 56–66 (retomada seletiva baseada em perfis)

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 56 | Rasterização MMI e desenho de polígonos | P |
| 57 | Profundidade e rejeição de fragmentos | P |
| 58 | Cache de texturas/paletas e formatos | P |
| 59 | Interpolação de perspectiva e coordenadas | P |
| 60 | Iluminação, material e shading | P |
| 61 | Alpha, translucidez e ordem de composição | A |
| 62 | Antialiasing, fog e sombras | P |
| 63 | VU0/VU1, transformação e qualificação exata | A |
| 64 | Transferência EE/VU e redução de sincronização | A |
| 65 | GS, renderização híbrida e fallback de precisão | A |
| 66 | Benchmark 3D e equivalência em hardware | P |

## Áudio — 67–73

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 67 | Mixagem em lote da SPU do DS | I |
| 68 | Decodificação PCM/ADPCM/PSG/ruído | P |
| 69 | Buffer, underrun e sincronismo áudio/vídeo | P |
| 70 | Saída SPU2 do PS2 e latência | P |
| 71 | Interpolação/reprodução fiel de amostras | P |
| 72 | Reduzir custo de áudio sem alterar o conteúdo | P |
| 73 | Testes longos de áudio e reprodução estável | F |

## Interface e plataforma PS2 — 74–84

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 74 | Build PS2SDK e ELF release | I |
| 75 | Inicialização de vídeo e apresentação de framebuffer | I |
| 76 | Layout das duas telas e escala | P |
| 77 | Entrada, gamepad e toque emulado | P |
| 78 | Menu de seleção de ROM e arquivos | P |
| 79 | Acesso host/USB/HDD e compatibilidade de caminhos | P |
| 80 | Configuração persistente e defaults seguros | P |
| 81 | Gestão de BIOS/firmware e erros claros | P |
| 82 | Save, reset e saída consistente | P |
| 83 | Consumo de RAM e recursos do frontend | P |
| 84 | Experiência em console real e compatibilidade de dispositivos | F |

## Diagnóstico — 85–92

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 85 | Perfis release, level 1 e level 2 | I |
| 86 | Contadores ARM9/ARM7, fallback, cache e ciclos | I |
| 87 | Hotspots com PCs, opcodes e contexto | I |
| 88 | Hitches de sessão e janela | I |
| 89 | Métricas GPU 2D/3D e áudio | I |
| 90 | Métricas de ROM, I/O e RAM | P |
| 91 | Controle do tamanho e custo do emulog | P |
| 92 | Comparativo entre commits na mesma cena e configuração | I |

## Testes e CI — 93–100

| Nº | Tarefa | Estado |
|---:|---|:---:|
| 93 | Testes portáteis de ARM/Thumb e flags | I |
| 94 | Testes diferenciais de memória, loops e scheduler | I |
| 95 | Comparação pixel a pixel de render 2D | I |
| 96 | Testes de DMA, áudio, geometria e captura | I |
| 97 | CI das quatro variantes e artefatos individuais | I |
| 98 | Controle de regressão de tempo/compatibilidade no hardware | P |
| 99 | Bateria de ROMs/homebrew e sessões prolongadas | P |
| 100 | Critério de release: estabilidade, desempenho e regressões | P |

## Ordem de trabalho atual

- Prioridade A: itens 7, 8, 13, 17, 19–24, 27–33 (CPU e picos da intro).
- Prioridade B: itens 45–55 (2D, sprites, tiles, composição e memória).
- Prioridade C: itens 35–44, 67–73 (memória e áudio quando houver gargalo).
- Prioridade D: itens 85–100 (diagnóstico, testes e validação consolidada).
- Itens 56–66 avançam seletivamente quando os perfis e testes demonstram benefício; translucidez geral, VU adicional e GS híbrido seguem adiados.

**Critério de fechamento:** medir os mesmos trechos de boot/intro (frames
60, 300, 600 e 1500) no level 1 para FPS e no level 2 para diagnóstico.
Não declarar 60 FPS nem estabilidade final apenas porque o CI passou.


### Lote CPU/2D — após 76e8bf1

- ARM9 e ARM7: cada encadeamento revalida o próximo evento e o estado
  de execução das duas CPUs; nunca amplia o orçamento original. ARM7 pode
  encadear até quatro blocos pequenos no mesmo intervalo elegível.
- Fallback: mantém a mesma cadência de promoção de PCs quentes, mas só chama
  o amostrador quando há uma amostra; decoder ARM usa tabela compacta para
  ALU imediato, transferências e branches. Os 4096 índices do decoder antigo
  foram comparados com o novo, sem mudança de handlers ou encodings.
- GPU2D: clipping antecipado de sprites affine (4/8 bpp e bitmap), coordenadas
  iniciais exatas e descarte antecipado de texels já ocluídos no DS.
  O comportamento de janela OBJ e prioridade transparente GBA é preservado.
- Itens 13, 16, 19, 21, 23 e 33 continuam parciais: faltam medidas no console,
  mais cobertura de instruções e eliminar os picos da intro sem comprometer timing.


### Lote boot/2D — após 6fd3496

- ARM9/ARM7: polling direto de RAM agora aceita LDRB e LDR imediato sem
  writeback, além de LDRH. Verifica assinaturas, alinhamento/rotação,
  registradores, condição do branch e orçamento exato; somente RAM mapeada
  e sincronização precisa para as larguras novas. Um prefixo conhecido que
  não cabe no intervalo retorna o custo mínimo sem iniciar compilação.
- ARM9: a rotina SDK de mailbox reutiliza o decode de seus dois trechos,
  mas compara todos os bytes atuais e a pipeline antes de cada retomada,
  inclusive em páginas diferentes. Remapeamentos, código automodificável,
  mudanças do literal e LR incompatível não reutilizam a assinatura.
- GPU2D: a máscara de janela participa do culling de tiles antes das leituras
  de VRAM; tiles integralmente permitidos podem usar a escrita direta.
  Composição RGB5 normal de modos 0/1 usa o caminho alpha especializado
  também quando há janelas, mantendo o override OBJ e a máscara de efeitos.
- Level 2 distingue polling de 8/32 bits e retomadas do cache de mailbox.
  Itens 13, 16, 19, 21, 23, 33, 48 e 49 permanecem parciais; o ganho na
  intro e a estabilidade do console ainda precisam de comparação real.

### Lote fallback, IRQ, cartucho e 2D — após 8be18fa

- **16, 23, 27, 28:** 28 pares de encodings ARM de ALU com LSL
  imediato passaram para a tabela compacta. A comparação dos 4096 índices
  preserva os handlers, incluindo os encodings de sistema e reservados.
  O perfil continua contando as mesmas classes e amostrando na mesma cadência.
- **19, 21, 29, 33:** prefixo de máscara IRQ compartilhado por ARM9 e ARM7:
  MRS/BIC ou MRS/ORR imediato seguido de MSR verificado, além da sequência
  de restauração existente. O MSR, as trocas de banco e as IRQs continuam
  no interpretador. MRS custa 2 ciclos no ARM9 e 1 no ARM7; sem ampliação
  do orçamento de ciclos.
- **18, 20, 23, 27, 39:** refill ARM e Thumb compartilha a consulta da
  página para duas instruções contíguas. Dados sempre lidos ao vivo;
  cruzamentos, remapeamentos, BIOS e MMIO mantêm o fallback original.
- **33, 42, 44:** AUXSPICNT/DATA estreitos usam os mesmos handlers e
  byte enables; transações que cruzam registradores permanecem no bus
  genérico. Não altera protocolo, comandos ou armazenamento de saves.
- **45, 47, 49, 53:** leitura de linha 8bpp contígua em 64 bits;
  descarte de pixels BG affine, extended e large já bloqueados por janela
  antes de consultar VRAM. BG large usa coordenadas incrementais e cache
  de página local. O avanço dos registradores affine é preservado.
- **86, 89, 93–96:** contadores dos prefixos IRQ nas duas CPUs mantidos
  no level 2; testes diferenciais de IRQ, fetch, MMIO e 576 linhas BG
  affine/bitmap adicionais (duas por caso, nos dois engines). O estado
  dos itens parciais não muda até haver cobertura e medidas suficientes.
- **Ainda pendente:** desempenho no PS2, pontos de fallback em slots de
  um ciclo, cobertura de instruções privilegiadas e transferências, custo
  de composição mais complexa e validação longa. Itens 56–66 mantidos
  adiados; nenhum frameskip ou mudança de quantum.

### Lote registradores, transferências e scanlines — após e6d6f8c

- **2, 3, 16, 23, 27:** os acessos fixos a PC e aos registradores
  invariantes R0–R7 (incluindo os operandos Thumb de três bits) usam
  diretamente o banco compartilhado. A tabela de ponteiros permanece
  para R8–R14 e operandos dinâmicos, preservando FIQ, IRQ e demais modos.
- **4, 5, 18, 20:** 44 loops LDM/STM e PUSH/POP passam a percorrer
  exclusivamente os bits presentes na lista, em ordem crescente. A
  sequência de leituras/escritas, o writeback, as exceções do ARM7/ARM9
  e o retorno por PC/SPSR continuam nos handlers originais.
- **6, 10, 13, 21:** os dois caminhos de commit esparso do dynarec têm
  fast paths para zero, um e dois destinos, sem varrer registradores
  ausentes. Um índice inválido rejeita o commit inteiro antes de qualquer
  escrita arquitetural. O commit por máscara visita só os destinos.
- **25, 26, 29, 32, 33:** o primeiro oferecimento ao backend calcula
  uma vez os prazos do evento e do outro processador; prazos vencidos
  ou simultâneos têm orçamento zero e não sofrem underflow. Cada bloco
  encadeado ainda revalida o estado e os prazos atualizados.
- **45, 47, 49, 53:** offsets de linha normal/invertida são reutilizados
  em tiles 4/8 bpp. BG affine/extended/large inteiramente bloqueado
  pelas janelas não lê VRAM nem visita pixels, mas avança exatamente
  BGX/BGY. Pixels já aceitos pela máscara dispensam a segunda checagem.
- **85, 86, 89, 93–96:** o perfil conserva os tempos e contadores
  existentes e acrescenta affineHiddenLines e windowCulled. Testes
  dos 65536 masks, transferências ARM/Thumb com bancos distintos,
  commits rejeitados e 288 linhas adicionais que revelam o BG depois
  de duas linhas ocultas, sem reiniciar as coordenadas.
- Os estados parciais continuam parciais: medir a intro no hardware
  e avaliar regressões reais, principalmente para slots de um ciclo,
  cobertura privilegiada, OBJ e composição. Itens 56–66 continuam
  adiados; não há frameskip, alteração de quantum ou desativação de 3D.

### Lote decode vivo, MMIO e mapa de texto — após 7319a0c

- **7, 8, 11, 13, 17, 21:** cada backend mantém dois caches de quatro
  assinaturas puras, um para polling de RAM e outro para loops de contagem
  ARM/Thumb. Reutilizam apenas o resultado do decoder, inclusive rejeições,
  após verificar pipeline, endereço, modo e palavras de código atuais.
  Não guardam ponteiros de páginas, valores de RAM, flags, orçamentos nem
  permissões. Um branch tomado de loop de contagem que não cabe retorna
  seu mínimo de três ciclos sem compilar outro bloco.
- **29, 30, 32, 33, 42, 44, 72:** caminhos de escrita estreita/word para
  IPCSYNC, IPCFIFOCNT/SEND, AUX SPI, ROMCTRL e ROMCMDOUT, IME/IE/IF e
  SPI interno do ARM7. Leituras estreitas de SPI/IME e escritas de
  SOUNDCNT dos 16 canais usam os handlers originais (inclusive catchUp,
  IRQ e FIFO). Transações abrangendo mais de um registrador conservam
  a implementação geral.
- **45, 47, 49, 53, 55:** mapa de tiles 4/8bpp com até duas linhas
  lógicas de 64 bytes por scanline. Consulta de mapeamento só depois
  do culling, leitura direta das entradas sem tag/hash por tile,
  fallback em VRAM sobreposta ou indisponível. Referência portátil
  lê as entradas pelo bus sem utilizar esse cache.
- **86, 89, 93–96:** level 2 registra pollDecodeReuse e
  counterDecodeReuse. Cobertura de alterações em todos os words da
  assinatura, colisões de PC, ARM/Thumb, máscaras IPC/IRQ/cartucho/SPI
  e os 16 canais de som; casos de mapa estreito/largo, scroll cruzando
  as duas metades e remapeamentos com VRAM sobreposta.
- Não se alteram os estados de conclusão global dos itens acima:
  os ganhos em FPS, o boot e a estabilidade de uma sessão longa no PS2
  precisam de medidas. 3D/VU, quantum, frameskip e compatibilidade de
  ROMs grandes continuam inalterados.

### Lote slots curtos, máscaras e caches — após 5df2b80

Baseline recebido (ARMSX2, Profile nível 2; FPS do DS, não do anfitrião):

| Frame | FPS da janela | Core ms | GPU2D A+B ms | GPU3D ms |
|---:|---:|---:|---:|---:|
| 60 | 4,06 | 245,31 | 1,05 | 0,01 |
| 300 | 23,82 | 41,26 | 10,66 | 0,00 |
| 600 | 10,74 | 92,37 | 22,35 | 0,00 |
| 900 | 11,53 | 85,99 | 17,26 | 6,14 |
| 1200 | 7,40 | 134,43 | 45,08 | 34,92 |
| 1500 | 5,63 | 176,79 | 64,28 | 38,48 |

Na última janela: cobertura JIT ARM9 75,86%, ARM7 68,97%;
350.003/255.949 ofertas sem slot (ARM9/ARM7); 267 misses de ROM
na sessão, nenhum na janela; cache de código ARM9 1.747.644/2.097.152
bytes. A VU1 passou no autoteste, mas o EE foi mais rápido.

- **7–9, 11–13, 17, 19–23, 29, 33:** os prefixos de máscara de IRQ
  aceitam retomada no BIC/ORR imediato ou ORR de restauração, inclusive
  quando só o MRS coube no slot anterior. O MSR continua no interpreter;
  escreve-se apenas o conjunto de registradores realmente executado.
  Os decoders de IRQ, fill RAM e cache walk memorizam assinaturas de código
  completas (inclusive rejeições), rechecando as palavras vivas e pipeline
  a cada entrada. Nenhum ponteiro, estado de registrador ou decisão de
  agendamento é memorizado. Os slots mínimos e os prazos não foram ampliados.
- **25, 26, 29, 32:** inserções antecipadas podem reutilizar a entrada
  consumida antes da compactação; inserção imediatamente antes da última
  tarefa evita busca binária. Empates permanecem FIFO, com teste de 100.000
  operações contra uma fila independente.
- **45–47, 49–51, 55:** cache de linhas de tiles 8→16 entradas e cache
  de pares RGB5 16→32 entradas. Linhas opacas uniformes retêm apenas um
  valor de cor para reutilização síncrona; desativar o cache invalida a
  última linha. O desenho DS evita checagens de prioridade OBJ quando não
  há OBJ e encerra a passagem normal de sprites se a janela já exclui
  todos eles. A passagem de OBJ-window e o comportamento GBA são mantidos.
  O renderer de referência agora não usa a saída antecipada de BG inteiro
  mascarado, para comparar essa otimização de forma independente.
- **85–92, 93–96:** os perfis incluem irqDecodeReuse, fillDecodeReuse e
  cacheDecodeReuse. O comparador `python3 tools/compare_ps2_profiles.py
  baseline.txt candidato.txt` alinha frames comuns, rejeita níveis
  diferentes e reporta variações em FPS, tempos e pontos percentuais
  de JIT. Testes adicionais cobrem retomadas IRQ, bancos e aliases,
  assinatura modificada, cache uniforme, paleta viva e ordem de eventos.

Nenhuma mudança em rasterização 3D/VU, quantum, frameskip ou qualidade.
Os estados I/P/F/A da lista mestre continuam conservadores: falta medir
o ganho no PS2/ARMSX2 e verificar sessões longas e novos títulos.

### Lote seguinte — pressão de cache e transições de tela

Logs da revisão 46f2114, janela terminada no frame 1500 (nível 2):
6,95 FPS contra 5,63 na revisão anterior, mas com 8.512 contra
17.282 polígonos; portanto não é um benchmark de cena equivalente.
ARM7 caiu de 68,97% para 42,20% de cobertura JIT, com 14.245
recusas por quota, zero deferrals por tempo e um reset por capacidade.
Upload GS permaneceu em 0,11 ms/frame.

- **Retenção JIT:** arena de intervalos livres não move código válido.
  Reservas são tentativas, commits usam apenas as palavras emitidas.
  Metadados aposentados, temporários de autoteste e variantes substituídas
  deixam de consumir espaço permanentemente; no limite, uma janela de
  128 KiB é selecionada pelo menor custo de recência dos blocos que cruza.
  A sonda de inicialização fica protegida; variantes fundidas são invalidadas
  antes de reutilizar endereços, e prefixos ainda válidos são preservados.
  Reconstrução de diretório/indexação precede nova emissão. Reset integral
  permanece como fallback de invariantes de propriedade/capacidade e de mapa.
- **Quota:** 24 admissões ARM7 (antes 16), preservando 6 ms; ARM9 permanece
  em 32/12 ms. Admissão inicial exige dois slots livres para emissão e
  validação, mas uma validação atômica ainda pode ultrapassar a janela
  temporal. Variantes opcionais verificam também espaço contíguo.
- **2D:** normalização da chave de alpha RGB5 quando a contribuição de
  uma camada é zero; máscaras de janela efetivamente uniformes dispensam
  inspeção horizontal/OBJ por pixel. A referência continua independente.
- **Diagnóstico:** codeArena registra maior intervalo contíguo, bytes
  recuperados, blocos/prefixos aposentados, falhas e pressão de metadados.
  hitchDetail registra quotas/reclaims por CPU, DISPCNT, BLDCNT e polígonos.
  Comparador distingue carga divergente (>20%), quotas, tempo de compilação,
  resets por capacidade e pior frame da janela.
- **Validação:** teste portátil da arena verifica endereços e sentinelas
  preservados, rejeição de intervalos inválidos e 10.000 operações
  aleatórias contra bitmap; testes de alpha, quota, renderer e parser.
  Execução das instruções R5900 e latência real de recolhimento ainda
  precisam ser verificadas no PS2/ARMSX2.

Sem frameskip, quantum alterado, mudança de capacidade nominal do cache,
redução de qualidade, nem alteração em 3D/VU.

### Lote 2D — transições, janelas e OAM

Após 949ee38 (CI com as quatro variantes ELF aprovada):

- **46, 48:** mudanças pequenas na classificação de OBJ alteram
  diretamente as listas de linhas afetadas, mantendo prioridade e ordem
  OAM. Limite conservador de 4 sprites e 64 operações de bucket; mudanças
  maiores, configuração diferente ou quebra de invariante reconstroem
  todas as listas. Mudanças sem efeito na classificação não fazem
  reconstrução. OAM, paleta e VRAM de desenho continuam lidos ao vivo.
- **49:** Win0/Win1 sem OBJ-window efetiva são preenchidas por intervalos
  contíguos, com resumo AND/OR calculado pela cobertura e interseção.
  Win0 continua prioritária. OBJ-window com máscara igual à externa
  deixa de renderizar sprites inúteis nos modos de display DS definidos.
- **50–51:** detectar BLDCNT sem efeito observável, incluindo modo 0,
  alvos faltantes e janela que mascara os efeitos. Semi-OBJ e alpha 3D
  continuam protegidos. Em texto sem OBJ/3D que necessita apenas do
  topo, eliminar clear/leituras da camada inferior e compor brilho
  RGB5 diretamente. Alpha com só uma contribuição evita tabela de
  pares e usa três consultas (ou cópia RGB5→RGB6 no coeficiente 16).
  Master brightness reutiliza a última transformação em sequências
  de cor idêntica, sem manter cache cruzando scanlines.
- **85–92:** perfil expõe objCachePatches, objPatchOps, rectWindowLines
  e topOnlyBrightLines (amostrado); comparador inclui tempos e métricas
  individuais de cada engine 2D.
- **55, 93–96:** 30.000 combinações de janelas com sentinelas e
  comparação por pixel; BLDCNT completo e matemática de brilho,
  2.400 sequências de edição OAM, comparação de scanlines e captura.
  A referência portátil usa a seleção direta de OBJ em vez da cache
  incremental. A checagem de compilação de produção permanece ativa.

Sem alteração nos clocks, frameskip, 3D/VU, resolução, áudio ou
comportamento de mapa JIT. O limite de edição incremental é uma escolha
conservadora; ganhos reais e comportamento em títulos variados aguardam
medição no PS2/ARMSX2.

### Lote — reaproveitamento JIT sem sobrescrita prematura

Perfil 949ee38 (não inclui a revisão f5b8092 dos sprites/janelas):
na janela final o ARM7 ficou em 71,13% de JIT e 0 recusas por quota,
contra 42,20% e 14.245 na revisão 46f2114; zero resets por capacidade.
Nos seis registros ocorreram 5 reclaims (2 ARM9, 3 ARM7), recuperando
290.284 bytes, sem falhas. As cenas tardias não são equivalentes em
geometria e carga de instruções. O log ARMSX2 tem 376 mensagens de
"rec block discard" contra 15 no teste anterior; não é uma medição
direta do custo nem prova causal, mas justifica investigar reemissão
de EE em endereços usados.

- A arena mantém uma marca máxima de endereços efetivamente emitidos.
  Reservas preferem o espaço ainda não comprometido, antes do best-fit
  dos intervalos recuperados. Resets lógicos preservam a marca;
  desligamento/reinicialização da alocação zera a marca. O espaço
  anterior continua disponível sem realocar código, inclusive quando
  uma reconstrução funde o intervalo livre com o final nunca usado.
- A contagem de bytes reemitidos é acumulada por arena, não por janela.
  O perfil registra virginBytes, reusedBytesTotal, windowRetires,
  reclaimMs e maxReclaimMs. O tempo de reclaim faz parte de compileMs;
  não deve ser somado novamente. Comparador exibe as novas métricas.
- Testes mantêm as sentinelas de código vivo, verificam a preferência
  por novos endereços, split após reset de mapa, fallback para best
  fit quando esgotado, contadores e 10.000 alocações aleatórias.
- Mantém os limites de memória e metadados (2048), a quota e as
  verificações diferenciais, instruções geradas e sincronização do I-cache.

O ganho de velocidade e a eventual redução de discards do emulador
externo ainda precisam ser medidos; o PS2 físico não possui esse
nível externo de recompilação.

### Lote — slots curtos e composição alpha por grupos

A revisão 6615365 compilou nas quatro variantes. O perfil 949ee38
mostra ainda 44.335/5.145 skips do filtro por orçamento (ARM9/ARM7),
331.254/242.606 sem slot e 16,11/18,20 ms de text backgrounds A/B,
além de 8,83/7,52 ms de composição. Os pares alpha amostrados
têm alta taxa de reutilização nas duas telas; a cena não é benchmark
equivalente aos testes anteriores.

- **7–9, 25–29:** o filtro pode reoferecer prefixos de polling RAM
  ou cache-walk quando seu mínimo aprendido é maior que o orçamento
  real, mas o prefixo atual cabe. Valida assinatura completa na página
  direta, pipeline e região de dados (na entrada de load), e só atua
  com quantum zero. O backend continua fazendo suas próprias validações.
  O cache-walk retorna o mínimo real da condição BLT, sem tentar compilar
  o bloco maior quando uma branch tomada não cabe no slot.
- **45–47, 50–51:** o cache de linhas de tiles mantém o último hit/store
  para map entries repetidas; linhas uniformes independem do H-flip.
  Em modo de composição de texto 0/1, grupos de quatro pixels sem 3D,
  sem OBJ no topo e com IDs uniformes compartilham a ação alpha.
  Grupos sem efeito convertem RGB5 em pares; quatro cores superiores
  e inferiores iguais exigem apenas uma consulta de blend. Máscaras
  parciais, IDs mistos, OBJ semi-transparente e 3D mantêm seus caminhos.
  Metadados de cor e linhas de captura permanecem iguais à referência.
- **85–92, 93–96:** shortBudget mede reofertas, uniformActionGroups e
  uniformColorGroups medem grupos (amostrados); atualização do parser.
  Testes cobrem BLDCNT e IDs mistos, colisões de cache, flips uniformes
  e reofertas reais de ARM9/ARM7 com deadline de dois ciclos nativos,
  incluindo assinatura falsa e cache-walk.

Nenhum clock, sincronismo, limite de cache JIT, frameskip ou algoritmo
3D/VU alterado. Reofertas e agrupamento têm custo de classificação;
o ganho líquido no EE/ARMSX2 ainda não foi medido.

### Lote — cobertura de OBJ em janelas

- **46, 48–49:** se a janela está resolvida, nenhum OBJ normal está
  visível e não existe OBJ-window efetiva, retornar antes do snapshot,
  cache de buckets, classificação e leituras de VRAM. A lista permanece
  válida ou será revalidada quando a visibilidade retornar.
- Em linhas densas (16 ou mais sprites normais) com máscara parcial,
  combinar a máscara da janela com os 256 bits de cobertura OBJ.
  Compressão exata de quatro bytes de máscara para quatro bits usando
  multiplicação de 32 bits; mantém claims prévios. Spans ocultos podem
  ser rejeitados mais cedo e o caminho de texels não repete a leitura
  da máscara. Não antecipar a preparação antes de concluir OBJ-window;
  linhas esparsas, GBA e renderizador de referência mantêm seu caminho.
- **85–92, 93–96:** contadores objMaskSkipLines e
  objWindowCoverageLines, comparador atualizado. Testes de todos os
  nibbles, claims e recortes contra bitmap escalar, mais renderização
  densa nas duas engines com janela inteira, parcial e OBJ-window
  real, incluindo edição de OAM após uma linha ocultada.

A escolha do limiar 16 é conservadora e experimental; os novos
contadores precisam de medição em hardware para ajustar o custo
de preparar a cobertura. Sem mudanças no clock, resolução ou 3D.

### Laboratório PCSX2 — baseline reproduzível

- [x] Preset isolado versionado, runner A/B de RELEASE, PROFILE L1 e L2,
  eventos de input por frame, RTC do DS fixo e término validado por DONE.
- [x] Checkpoints CT16 por tela, ciclos/PCs das CPUs, gates, tempos e
  pico de cada janela, testes portáteis do protocolo e do comparador.
- [ ] Smoke test com PCSX2 real, Xvfb e dumps privados; validar HostFS,
  relógio e estatísticas antes de interpretar os tempos.
- [ ] Calibrar cenários de transição no jogo, repetir três vezes e
  comparar com o PS2 real antes de ajustar heurísticas do renderer/JIT.

Procedimento persistente: [PS2-PCSX2-LAB.md](PS2-PCSX2-LAB.md).

### Execução PCSX2 sem instrumentação especial

- [x] PCSX2 2.8.2 oficial, Xvfb autenticado, GS software e Mesa llvmpipe
  chegaram ao ELF normal, com BIOS/firmware/ROM privados reconhecidos.
- [x] Isolado bloqueio de boot: Instant VU1 desligado impede construção
  do core no cenário desktop; ligado isoladamente, apresenta frame 1.
  Clock nominal, cycle skip 0, MTVU e demais speedhacks desativados.
- [x] Runner externo `tools/pcsx2_native.py` usa o profiler nativo e
  aceita ELFs históricos, sem mudar o core nem ativar LAB_V1.
- [x] Smoke test nativo frame 60 em RELEASE, PROFILE L1 e L2:
  ambos os hashes e ciclos DS idênticos na revisão 3fe889b.
- [x] Corrigido o boot sem Instant VU1: envio por DMA VIF1, espera
  de DMA e MARK, autoteste VU1 aprovado e ELF normal apresentando DS.
  Original e candidato compilados no mesmo toolchain reproduziram a
  falha e confirmaram a correção, respectivamente.
- [x] Preset sem Instant VU1 por padrão; `--instant-vu1` reservado
  às builds históricas. `--require-vu1` valida autoteste e fallback.
- [x] Validar janelas de menu no PCSX2: 17 checkpoints iguais no
  primeiro A/B e novo fixture original com hashes de referência.
- [ ] Comparar gameplay amplo contra o console físico. Tempos
  emulados não equivalem ao timing do PS2 físico.

### Lote — benchmark por janela e segundo cenário original

- **34, 55, 92, 98–100:** o runner nativo compara checkpoints das
  duas telas e ciclos DS, valida toda a sequência, aceita repetições
  alternadas A/B, B/A, exclui a introdução por `--measure-from` e
  só agrega janelas com contagens ARM9/ARM7 iguais entre as revisões
  e repetições. Captura externa e input continuam sem alterar o guest.
- Um fixture NDS de autoria própria (`tools/make_ps2_test_rom.py`) gera
  um arquivo mínimo de direct boot com dois engines, tiles 4bpp
  transparentes/opacos, flips, duas camadas e alpha. Não inclui logos
  comerciais, ROMs de jogos, BIOS nem firmware. Uma referência escalar
  independente calcula os hashes CT16 estáticos esperados. O runner
  pode rejeitar uma imagem que diverge deles mesmo sem baseline.
- O pacote de validação inclui testes de geração determinística,
  cabeçalho e CRC, referência pixel a pixel, hashes esperados, janelas
  de carga diferente, checkpoint ausente/duplicado e execução de CLI.
- Item 92 passa a I: A/B real nas mesmas condições já foi executado,
  inclusive um cenário de menu com 17 checkpoints iguais. A análise
  precisa de repetições antes de declarar ganhos pequenos.
- 34, 98 e 99 permanecem P: testes no PCSX2 e mais de um workload não
  substituem console físico, validação de áudio e uma bateria ampla de ROMs.
  O objetivo de 60 FPS não foi alcançado. Nenhuma alteração de clocks,
  frameskip ou qualidade foi feita.

**Gates de release (100, ainda parcial):**

1. CI verde nas quatro variantes e validação dos autotestes nativos.
2. ELF release e perfis L1/L2 inicializam no preset estrito, sem
   Instant VU1, patches, overclock ou frameskip.
3. Sessões longas sem input e fixture original passam nos checkpoints.
4. Cenário de menu/transition reproduzido com hashes/ciclos e carga
   comparáveis; testar áudio, saves, captura e entradas em mais de uma ROM.
5. Comparações L1 A/B e B/A repetidas no mesmo hardware e cena, sem
   regressão comprovada; guardar dados por janela, excluindo a logo inicial.
6. Validar no PS2 físico e nos meios de armazenamento suportados antes
   de promover uma release estável. Sem esta etapa, classificar como
   experimental, mesmo com CI e PCSX2 aprovados.

### Lote — par de branches ARM ociosas (13, 23, 25, 26, 31, 33, 34)

O fixture original revelou dois loops ARM `B .` permanentes, o que
consumia aproximadamente 500 ms de core por frame. O scheduler
pode contabilizar o par sem repetir fetch/dispatch: ambos os CPUs
devem estar ativos em ARM, opcode exato, pipeline atual igual à RAM
direta (sem BIOS/MMIO/VRAM/ROM ou fetch cruzando página) e quantum
zero. Só contabiliza as instruções que iniciariam antes do próximo
evento. Eventos e prazos ARM9/ARM7 não mudam.

O frontend PS2 habilita a otimização; o core mantém uma opção para
testes diferenciais com o caminho escalar. Os contadores de
instruções e classe ARM branch permanecem exatos, enquanto os
contadores idleArm9Instr/idleArm7Instr revelam o trabalho agrupado.
Não altera o WFI/HALT geral; 31 permanece parcial. O ganho do
fixture (~2,00 → 10,52 FPS) não representa ganho em Advance Wars.

### Gate de carga e configuração de build (74, 85, 92, 97, 99)

O runner ganhou uma opção que exige todas as janelas de perfil e as
contagens de instruções equivalentes, também entre repetições.
A compilação PS2 guarda flags e revisão em stamps independentes e
gera dependências de headers; a alteração de perfil/quantum/VU1
não mistura objetos antigos. Testes automáticos verificam rebuild,
link sem mudanças, troca de perfil e headers. Não altera o número
de tarefas consideradas concluídas.

### Fade do engine A e teste de captura (51, 52, 55, 95)

O scheduler síncrono prova quando a linha bruta não será lida
pela captura. Display off/brilho máximo em modo text podem então
ignorar a composição do engine A; captura ativa ou pendente
mantém o render original. Fixtures originais de fade e captura da
imagem bruta conferem CT16, ciclos e instruções no PCSX2. A
otimização reduziu o custo na transição do Battle Menu, não nas
janelas estáveis. O item 52 segue parcial (outros modos de captura
e FIFO pendentes).

### Comparação exata por MMI (46, 49, 54, 55, 83, 95)

A igualdade de snapshots OAM usa quadwords no EE com checagem
de alinhamento, comparação de cada byte e fallback em caso de
falha no self-test. O renderer continua lendo os atributos
atuais e patchando os buckets como antes, inclusive DMA/OAM
alterados durante o frame. Fixture original de dois sprites
verifica as duas telas em ELF real. Os itens 54 e 55 seguem
parciais: outras rotinas MMI e a meta de velocidade nativa ainda
não foram concluídas.

### Lote 3D — spans indexados de 4 bpp (56, 58, 60, 66, 89, 95)

O rasterizador síncrono usa um caminho específico para textura indexada
de 4 bits dentro de um banco, paleta contígua, iluminação plana,
interpolação linear, modulação opaca, sem AA e profundidade estrita.
O resto permanece no caminho geral. Cache de até 16 cores moduladas por
span; stepper de coordenadas, profundidade e atributos preservados.
37 cenas portáteis comparadas pixel a pixel com a referência, com
12 cenas focadas em índices, transparência, repetição, espelhamento,
profundidade W/Z e fallbacks. Testes nativos usam VU1 estrito.

Sem input, 25/25 checkpoints e janelas com CPU equivalente. Na janela
final (1500), GPU3D 37,54 → 12,88 ms/frame e FPS 7,39 → 9,01.
No Battle Menu a condição não ocorreu: FPS acumulado permaneceu 6,42,
17/17 CT16/ciclos; janelas 780 e 900 têm diferenças de contagem ARM9
compatíveis com a sequência externa de input (excluídas das comparações
de carga). O novo fixture 3D original e o parsing de métricas por
janela complementam o laboratório. Os itens 56, 58, 60 e 66 foram
retomados como parciais, não concluídos. MMI, AA, perspectiva,
formatos adicionais e validação em console físico permanecem pendentes.

### Lote 3D — extensão de spans opacos (57, 58, 60, 62, 66, 89, 95)

O caminho indexado passou a incluir formatos de 2/8 bpp, AA,
comparação de profundidade por margem e os modos decal/toon/highlight
quando o span é opaco, a cor é plana e a interpolação é linear.
Persistem as verificações de VRAM/paleta contígua e os fallbacks.
Os contadores de elegibilidade separam mapeamento, paleta, modo,
cor, perspectiva e profundidade, para direcionar os próximos lotes.

O renderer diferencial cobriu 73 frames, ambas as camadas de AA,
profundidade, atributos e stencil. Os três fixtures nativos (120
frames) mantiveram CT16, ciclos e carga de CPU, com GPU3D 29,17 →
17,30, 33,44 → 20,48 e 34,20 → 20,03 ms/f. O trabalho de 57 e
62 volta a parcial, não concluído: perspectiva, transparência,
fog, sombras e validação física seguem fora deste lote.
Os resultados por janela e as limitações estão no manual PCSX2.

### Lote 3D/laboratório — perspectiva indexada (56–60, 62, 66, 89, 92, 95, 97–100)

- Interpolação de perspectiva inteira exata para spans indexados opacos
  com W positivo de até 16 bits e extensão de até 256 pixels. O quociente
  de 8 bits passa a ser atualizado por resto incremental (com divisão
  somente quando necessário). Mantém arredondamento direcional,
  W/Z-buffer, AA, depth-equal e os shaders qualificados. Condições
  fora desses limites usam o rasterizador geral. Item 59 passa de A
  para P: perspectiva geral, translucidez e outros formatos ainda faltam.
- O caminho 4 bpp linear antigo volta a ser testado antes da classificação
  de rejeições da extensão, reduzindo trabalho desnecessário. A seleção
  linear/perspectiva ocorre por span em duas especializações do shader,
  evitando o custo por pixel detectado na regressão do Battle Menu.
- Testes de 109 frames completos e 3.270.750 pixels variados; fixtures
  originais de perspectiva Z e W + AA com resultados nativos equivalentes.
  A verificação sintática de produção inclui GPU3D em release, L1 e L2.
- Bateria PCSX2 sequencial de cinco fixtures originais, com cenários
  opcionais de ROM pessoal. Gate de regressão explícito no exportador:
  exige VU1 aprovado, mesmo perfil, checkpoints e trabalho ARM9/ARM7
  iguais antes de comparar duração de core/GPU3D. Novos campos de fase
  GPU2D A/B e pressão JIT nos relatórios orientam o próximo lote. Os itens 98–100
  permanecem P até ampliar a cobertura e validar em hardware real.

### Lote CPU/2D/laboratório — espera assimétrica e máscaras (13, 23, 25, 26, 31, 34, 49, 50, 55, 92, 94, 95, 98–100)

- Quando uma CPU está em HALT e a outra executa B . ARM incondicional
  verificado em RAM direta, o scheduler contabiliza os slots originais
  até o próximo evento, sem alterar pipeline/prazo da CPU parada.
  Testes diferenciais incluem wake agendado dos dois processadores.
- Os grupos de quatro pixels dos modos 0/1 sem 3D agora reconhecem
  máscaras de efeitos de janela totalmente desligadas ou ligadas;
  máscaras mistas continuam no caminho individual. Testes cobrem todas
  as combinações de máscara e IDs de camada.
- O experimento de cache de quatro linhas de tiles opacos passou nos
  testes de imagem, mas foi rejeitado pelos gates de GPU2D do jogo
  pessoal. A cache de uma linha anterior foi restaurada.
- O laboratório ganhou três homebrews originais, totalizando oito,
  hashes independentes para os novos cenários e limites opcionais
  por motor 2D, GPU3D e core tanto no exportador quanto na bateria.
  A bateria valida a equivalência entre repeats e usa as medianas.
- Os itens 31, 49, 55, 98–100 continuam P: há mais modos, cenas, IRQ,
  compatibilidade e hardware físico a validar. As metas de FPS
  continuam abertas. O próximo foco deve ser o custo dos prefixos
  ARM9 por orçamento/evento (13) e tiles/composição 2D (45–55).

**Estado de publicação:** os ganhos dos três homebrews foram
confirmados na candidata corrigida, porém a média GPU3D da sessão
pessoal de 1500 frames excedeu o gate de 2% (3,82 → 3,95 ms/f).
Os hashes, ciclos e contagens de CPU foram idênticos, e o core variou
+0,12%. Scheduler e composição ficam em validação na branch
`lab/window-idle-text`; somente ferramentas, fixtures e relatórios
entram na master. Não alterar o status dos objetivos de runtime até
isolar a causa e repetir as comparações.

### Isolamento e recuperação da otimização de espera ARM (13, 23, 25–26, 31, 34, 49–50, 55, 92, 94–95, 98–100)

- CI anterior da master e referência de 1500 frames reproduzidas; posições
  e tamanhos dos 51 símbolos selecionados iguais à build anterior.
- A candidata de scheduler isolada passou no teste longo (+0,014%
  GPU3D, -0,036% core). A candidata de janelas isolada reproduziu
  a regressão (+3,666% GPU3D). O diagnóstico de layout revelou alteração
  do código produzido por LTO, inclusive tamanho de drawPolygon.
- A versão conservadora mantém o scheduler e acelera somente grupos de
  quatro pixels com os efeitos de janela desligados; outros grupos
  preservam o caminho anterior. Passou no teste longo (+0,0% core,
  -0,014% GPU3D, 25/25 CT16/ciclos/CPU). A qualificação final
  também inclui o Battle Menu e homebrews independentes.
- Relatórios incluem o maior delta absoluto e percentual por janela.
  Novo comparador de layout dos ELFs documenta deslocamentos, tamanhos
  e alinhamento sem inferir causalidade de I-cache.
- Próximo alvo CPU identificado por perfil: transferências condicionais
  LDMIA/STMIA de um registrador em slots curtos. Um homebrew original
  verifica cópia de 64 palavras, condição falsa e writeback em RAM;
  falha deliberada possui uma assinatura gráfica diferente.

- Qualificação conservadora final: Battle Menu 17/17 CT16/ciclos/CPU,
  GPU3D -0,037%, core +0,008%; homebrews de janela, HALT ARM9 e
  HALT ARM7 reduziram core 3,08%, 58,93% e 71,91%, respectivamente.
  Cópia condicional original: 2/2 CT16/ciclos/CPU, core -0,066%;
  controle negativo reconheceu a assinatura de erro esperada.
- Publicação aceita: scheduler assimétrico e grupos de janela
  conservadores. A variante ampla de janela continua rejeitada.
  Os resultados são do PCSX2, não medições de hardware físico.
  Os 60 FPS, precisão de áudio e compatibilidade ampla continuam
  pendentes; não alterar a contagem de objetivos concluídos.
