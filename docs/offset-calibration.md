# Calibração de offset da fase R

Com montagem completa, fontes ligadas e corrente primária nula, conecte GPIO7
ao GND e resete com `CALIB_IS_ON=0`. Os dois canais do MCP4922 ficam no neutro
nominal 2048 e o LED de GPIO48 pisca (250 ms por nível) indefinidamente. Solte o
botão, levando GPIO7 a 3,3 V, e ajuste o offset. Após terminar, pressione
novamente para GND. Cada nível deve permanecer estável por pelo menos 1 s;
oscilações reiniciam essa contagem. Durante toda a espera o ADC está parado e o
DAC permanece neutro. O segundo acionamento deixa o LED aceso durante a medição
da fase R e a gravação em NVS. Após sucesso, o LED apaga e a malha inicia. Em
falha, o LED permanece aceso e o controle não inicia. Solte o botão antes do
próximo reset para reutilizar o offset salvo. A solicitação continua sendo
somente no boot. GPIO48 é uma saída digital ativa em nível baixo para LED
convencional (0 acende, 1 apaga); não envia protocolo de LED RGB endereçável.
`TEST_IS_ON` não impede calibração. Sem registro válido, o padrão é 1,65 V. A
calibração não determina polaridade.

O proprietário do ADC no Core 1 usa a mesma LUT calibrada, DMA (1 canal, 14,4 kHz)
e escritas SPI no neutro da operação (sem FOH nem FIR). O controlador é ignorado,
pois sua ação não seria aplicada. A acomodação tem dez blocos de um segundo de
amostragem, com ADC parado/esvaziado e pausa de um tick entre blocos para
permitir executar IDLE1. O último bloco emenda na captura de 1.440 frames/100 ms,
sem pausa ou descarte dentro da janela medida. A duração total inclui as pausas.
Guarda as tensões calibradas do ADC da fase R. Só neutro é enviado ao MCP4922.

Depois de parar ADC e esvaziar o pool, calcula e mostra para a fase R: N,
média/DC, RMS total, desvio padrão populacional, mínimo e máximo. O offset usado
é a média aparada do ADC: retira 144 valores de cada extremo e calcula a média
dos 1.152 restantes. A média integral reportada e o offset aparado podem diferir
em presença de outliers. Nunca usa RMS como offset. O buffer temporário consome
5.760 bytes, liberados antes do controle normal. Ordenação, estatística e NVS
não ocorrem durante aquisição.

Persiste UM blob na namespace `adc_offsets`, chave `calibration_v3`:
`uint32 version=3`, `uint32 sample_count=1440`, um float de offset R e um
relatório ADC R. O relatório tem cinco floats nesta ordem: média, RMS total,
desvio padrão, mínimo e máximo. Layout nativo ESP32-S3, little-endian, IEEE
float de 32 bits (32 bytes). Não é protocolo portátil. Apenas `calibration_v3` é
lido. Registros antigos (`calibration_v2`) são ignorados; na ausência de v3
válido, usa 1,65 V até nova calibração. Não é necessário apagar a partição NVS
para recalibrar. Não há erase/migração automática na inicialização. A RAM só
recebe o novo offset após sucesso do commit, e o controlador é reinicializado
antes do loop.

Amostras inválidas, erro ADC/SPI, backlog maior que quatro, overflow DMA ou falha
NVS impedem iniciar a operação. Falha DAC retém contexto e requer reset. Gravação
sob queda de energia usa garantias NVS e ainda não foi testada fisicamente por
esta mudança.

Não remova o sensor para calibrar: campo residual, deriva e montagem incompleta
podem aparecer como offset. O firmware não distingue esses efeitos. Os testes
host cobrem estatísticas, média aparada, dados inválidos, falha de commit,
recarregamento v3 e rejeição de versões antigas; não simulam ADC/DMA.
