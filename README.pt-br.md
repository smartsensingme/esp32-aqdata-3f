# Arquitetura de Controle Digital de Alta Performance (ESP32-S3)

*Leia em outros idiomas: [English](README.md)*

Uma arquitetura de controle digital de latência ultrabaixa e otimizada em bare-metal para o ESP32-S3. Este projeto demonstra como implementar um **controlador Proporcional-Ressonante (PR) com requisitos temporais** para sistema monofásico (fase R), acoplado a uma tabela de seno de 60 Hz com taxa fixa e telemetria pelo console USB.

## Arquitetura Central

A interrupção DMA do ADC e a tarefa proprietária do controle ficam no Core 1. O processamento RMS e a apresentação dos diagnósticos ficam no Core 0. A afinidade reduz competição, mas interrupções, locks compartilhados do kernel e flash/cache ainda podem introduzir jitter; os resultados medidos não garantem hard real-time.

- **Core 1:** Processa um frame de uma conversão ADC (fase R) a 14,4 kHz, executa PR+I diretamente sobre o erro bruto calibrado (sem filtro FIR) e escreve em um único MCP4922 (canal A = fase R, canal B = neutro). No modo demo, uma LUT de 240 posições fornece um seno de 60 Hz no canal A. O barramento SPI dedicado permanece reservado; as esperas pelo hardware têm timeout e os erros são verificados.
- **Core 0:** Usa handoff atômico para a captura RMS e consulta a conclusão uma vez por tick. Executa os logs RMS e a apresentação dos diagnósticos. O suporte a Wi-Fi/MQTT foi removido.

## Principais Características

- **Disparo Contínuo via DMA do ADC**: Libera a tarefa de controle por callbacks de frame DMA do ADC. O instante de amostragem é distinto do instante de execução do callback e da tarefa.
- **Cadência exata de 60 Hz por LUT**: O controlador ADC é configurado para 14,4 kHz no canal R (`ADC_CHANNEL_3`, 1 conversão por frame), produzindo exatamente 240 amostras por ciclo de 60 Hz. No modo demo, uma LUT de 240 amostras avança uma posição por frame.
- **Driver SPI DAC em Bare-Metal**: Usa escrita direta nos registradores SPI/GPIO para um único chip MCP4922 (`CS1`), com reserva exclusiva do barramento, esperas limitadas pelo hardware e tratamento de erro. Os relatórios registram custos medidos e limitações.
- **Controlador Proporcional-Ressonante (PR)**: Componente `esp_pr` multirressonante amortecido, com ganho proporcional comum, sintonia por ramo, saturação e anti-windup configurável. Veja [API, equações e testes](components/esp_pr/README.md).
- **Diagnóstico de Tempo Real**: `esp_rt_diagnostics` acumula tempos, overruns e eventos na task de controle. `esp_rt_diagnostics_reporter` transfere snapshots para uma task no Core 0 e classifica janelas possivelmente afetadas pelos próprios logs.

## Estrutura do Projeto

* `managed_components/esp_mcp4922/`: Driver MCP4922 obtido por Git e fixado em `main/idf_component.yml`; alterações do código pertencem ao repositório independente do driver.
* `components/esp_pr/`: Controlador PR reutilizável e testes no computador.
* `main/app_control.c`: Configuração e chamadas diretas ao `esp_pr`, estado da fase R, conversão bipolar para DAC e cálculos de RMS.
* `main/app_diagnostics.c`: Integração do diagnóstico, eventos do ADC e apresentação assíncrona no Core 0.
* `main/main.c`: O orquestrador. Configura a arquitetura dual-core, o DMA do ADC e executa a seção crítica de altíssima velocidade.

## Diagnóstico do laço

A cada janela de 5 segundos, o reporter publica contagens da janela e totais desde a inicialização. `pool_lost` é perda confirmada pelo buffer do ADC; `backlog` indica atraso acumulado recuperável; `read_errors` indica que uma notificação não pôde formar um frame completo; e `cycle_overruns` compara o tempo em ciclos de CPU com o período exato de 1/14.400 s. O deadline em microssegundos do componente é arredondado para 70 us, enquanto a comparação em ciclos preserva o limite de aproximadamente 69,44 us.

`quiet` e `log-affected` classificam possível interferência da apresentação; nenhuma classificação prova ausência de jitter. Um FIFO de timestamps com sequência mede a latência callback→tarefa, e resumos de etapas/intervalos ajudam a localizar atrasos. Essas medidas não observam diretamente o instante de conversão ou a borda física de LDAC.

A configuração versionada usa `-O2`, opções suportadas de IRAM para FreeRTOS/SPI/ring buffer, CPU em 240 MHz, RMS e logs ativos. Uma falha real de transferência DAC para a aquisição e suspende o proprietário, mantendo a reserva de um SPI possivelmente ativo; é necessário reset.


## Configuração de Hardware

* **Entrada do ADC (ADC1)**: GPIO 4 (Fase R / `ADC_CHANNEL_3`)
* **SPI do DAC (SPI2, 1 chip MCP4922)**: MOSI (GPIO 17), SCK (GPIO 18), LDAC (GPIO 21), CS1 (GPIO 15)

## Como Compilar e Rodar

1. Clone com submódulos (`git clone --recurse-submodules https://github.com/smartsensingme/esp32-aqdata-3f.git`) ou execute `git submodule update --init --recursive` em um checkout existente.
2. Ative seu ambiente ESP-IDF v6.0 (`. export.sh`).
3. Compile e grave:
   ```bash
   idf.py build flash monitor
   ```

---
![SmartSensing.me Logo](https://smartsensing.me/ssme-logo.png)

## 📝 Descrição

Este projeto faz parte do ecossistema **SmartSensing.me** e vai além dos exemplos básicos encontrados na internet. Aqui, aplicamos os fundamentos reais da engenharia de instrumentação e sistemas embarcados de alta performance.

Diferente de conteúdos superficiais voltados apenas para cliques, este repositório entrega:
- **Ineditismo:** Implementações originais baseadas em quase 30 anos de experiência acadêmica.
- **Densidade Técnica:** Uso profissional do framework ESP-IDF e FreeRTOS.
- **Didática:** Código documentado e estruturado para quem busca evolução técnica real.

> "Transformamos sinais do mundo físico em inteligência digital, sem atalhos."

---

## 🛠️ Tecnologias
- **Hardware Target:** ESP32-S3
- **Framework:** ESP-IDF v5.x / v6.x
- **Linguagem:** C / C++
- **Simulação:** LTSpice (Modelagem de Sensores)

---

## 👤 Sobre o Autor

**José Alexandre de França** *Professor Adjunto no Departamento de Engenharia Elétrica da UEL*

Engenheiro Eletricista com quase três décadas de experiência no ensino de graduação e pós-graduação. Doutor em Engenharia Elétrica, pesquisador em instrumentação eletrônica e desenvolvedor de sistemas embarcados. O SmartSensing.me é o meu compromisso de elevar o nível da educação tecnológica no Brasil.

- 🌐 **Website:** [smartsensing.me](https://smartsensing.me)
- 📧 **E-mail:** [info@smartsensing.me](mailto:info@smartsensing.me)
- 📺 **YouTube:** [@smartsensingme](https://youtube.com/@smartsensingme)
- 📸 **Instagram:** [@smartsensing.me](https://instagram.com/smartsensing.me)

---

## 📄 Licença

Este projeto está sob a licença MIT.

## Calibração de offset na partida

O offset do ADC da fase R usa +1,65 V como padrão. GPIO7 baixo na partida
solicita calibração e persistência em NVS (`calibration_v3`) antes de iniciar a
malha. Ambos os canais do MCP4922 iniciam no ponto médio (2048). Veja o
[procedimento de calibração](docs/offset-calibration.md) para ligação, condição
de erro zero, configuração e tratamento de falhas.

## Comissionamento do controlador

A operação monofásica (fase R) usa os ganhos provisórios em `main/app_control.h`
diretamente sobre o erro bruto do ADC (`esp_fir` foi removido do projeto).
Apenas `TEST_IS_ON` (seno de teste monofásico) e `CALIB_IS_ON` (polaridade)
selecionam modos de compilação. Ambos zero fecham a malha da fase R
continuamente. Relatórios DC/RMS a cada 10 s, e detalhes DAC/ADC da fase R a
cada 60 s. Veja [operação atual](docs/operation-modes.md).

O controlador atual acrescenta um ramo integral `esp_pid` em paralelo ao PR.
Veja [integração PR/PID e comissionamento](docs/pr-pid-integration.md) para o
anti-windup coordenado da soma, estatísticas AC/DC, escala com Rs medido de
1,985 kΩ e limitações da validação física.

Os relatórios separam média, RMS total e RMS AC, inclusive em DC. O offset usa
média aparada diretamente das amostras calibradas do ADC; não usa RMS como
offset. Veja [RMS e calibração](docs/rms-and-offset.md).
