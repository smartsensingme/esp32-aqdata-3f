#pragma once

#include "app_parallel.h"
#include "esp_attr.h"
#include <stdbool.h>
#include <stdint.h>

// Constants for Outgoing Control Effort (Telemetry)
#define RMS_BUFFER_SIZE 1440 // 100 ms: 6 ciclos de 60 Hz / 5 de 50 Hz

#define DAC_MAX_CODE 4095U
// Midpoint code for zero bipolar action, independent of ADC input offsets.
#define DAC_NEUTRAL_CODE 2048U
// Carga (Ohms) que transforma a tensão do condicionador em corrente.
#define R_LOAD 1985.0f
// Measured common Vref=3.36 V. Conditioner gain=2 remains the schematic
// assumption (Vac = 2*V_DAC - Vref in [-Vref, +Vref]).
#define DAC_REFERENCE_V 3.36f
#define CONDITIONER_REFERENCE_V 3.36f
// Número de espiras da bobina de compensação (N2 = 1800).
#define N_COIN_TURNS 1800.0f

// Faixa bipolar física Vac aplicada ao resistor Rs (mapeada em 0..4095).
#define CONTROL_OUTPUT_MIN_V (-DAC_REFERENCE_V)
#define CONTROL_OUTPUT_MAX_V (DAC_REFERENCE_V)

// Fator de conversao entre a escala de identificacao (V_DAC em app_identify.c)
// e a escala de comando fisica Vac = 2*V_DAC - Vref (mapeada em 0..4095):
// dVac/dV_DAC = 2 * (4096 / 4095) ~= 2.0004884.
#define APP_CONTROL_VAC_PER_VDAC (2.0f * (4096.0f / (float)DAC_MAX_CODE))

// Sintonia analitica para o prototipo real (N2=1800, K_total=0.5449
// V_ADC/V_DAC, tau_in=33.0 us, tau_2=75.31 us, Td=61.84 us), convertida para
// Vac (+/-3.36 V).
#define APP_CONTROL_KP (0.775592f * APP_CONTROL_VAC_PER_VDAC)
#define APP_CONTROL_KI (10298.6648f * APP_CONTROL_VAC_PER_VDAC)
#define APP_CONTROL_KR60 (146.8865f * APP_CONTROL_VAC_PER_VDAC)
#define APP_CONTROL_KR120 (73.5490f * APP_CONTROL_VAC_PER_VDAC)
#define APP_CONTROL_KR180 (73.7250f * APP_CONTROL_VAC_PER_VDAC)
#define APP_CONTROL_KR300 (37.1436f * APP_CONTROL_VAC_PER_VDAC)
#define APP_CONTROL_KR420 (37.5634f * APP_CONTROL_VAC_PER_VDAC)

// Amortecimento (wc / (2*pi) = 3.1416 / (2*pi) = 0.50 Hz) e avanco de fase
// (rad).
#define APP_CONTROL_PR_DAMPING_HZ 0.50f
#define APP_CONTROL_PHI60_RAD 0.064137f
#define APP_CONTROL_PHI120_RAD 0.128224f
#define APP_CONTROL_PHI180_RAD 0.192213f
#define APP_CONTROL_PHI300_RAD 0.319703f
#define APP_CONTROL_PHI420_RAD 0.446240f

// Pesos do anti-windup coordenado (w_PR + w_I = 1.0).
#define APP_CONTROL_AW_WEIGHT_PR 0.15f
#define APP_CONTROL_AW_WEIGHT_I 0.85f

// State exposed to main.c
extern app_parallel_t pr_fase_r;

/**
 * @brief Inicializa o controlador PR + I (esp_pid) da fase R.
 *
 * PR e I usam toda a faixa, com tracking comum da soma aplicada e zera o
 * estado da fase R. Deve ser chamada antes de iniciar o laco de controle.
 */
void app_control_init(void);
// Prepare the symmetric software command bound before ADC acquisition.
void app_control_init_with_limit(float limit);

/**
 * @brief Soma PR e PID integral, com tracking comum da saturacao.
 *
 * Processa o erro atual usando o estado da fase indicada e satura a soma das
 * parcelas proporcional e ressonantes no limite simetrico configurado por
 * CONFIG_APP_CONTROL_LIMIT_MV (escala de comando do software).
 * O coordenador limita a soma e corrige os estados PR/I com uma unica
 * diferenca de saturacao, sem reservas de faixa por ramo. As correcoes
 * locais sao desativadas. O proporcional esta apenas no PR (PID Kp=Kd=0).
 * Em falha numerica, reinicializa apenas esta fase e retorna 0 V.
 *
 * @param controller Ponteiro para o estado do controlador da fase processada.
 * @param error Erro atual da malha (sem filtragem FIR), em volts.
 * @return Acao de controle limitada a +/-CONFIG_APP_CONTROL_LIMIT_MV/1000,
 *         na escala de volts do software, ou zero em falha numerica.
 */
float app_control_process_phase(app_parallel_t *controller, float error);

/**
 * @brief Converte uma acao de controle bipolar para o codigo do DAC de 12 bits.
 *
 * Aplica saturacao defensiva e realiza o mapeamento linear:
 * CONTROL_OUTPUT_MIN_V -> 0, 0 V -> 2048 e CONTROL_OUTPUT_MAX_V -> 4095.
 * O resultado e arredondado para o inteiro mais proximo. Entradas nao finitas
 * produzem o codigo de 0 V (2048).
 *
 * @note A faixa +/-3.36 V corresponde à tensão bipolar física Vac aplicada
 *       sobre Rs após o condicionador (Vac = 2*VDAC - Vref).
 *
 * @param control_voltage Acao de controle desejada, em volts (Vac).
 * @return Codigo inteiro de 12 bits no intervalo [0, DAC_MAX_CODE].
 */
uint16_t app_control_voltage_to_dac(float control_voltage);

/* RMS-worker only: request a capture; false if one is pending or unread.
 * Control task exclusively owns the sample index and buffer writes. */
bool app_control_request_capture(void);

// Control-task only; returns true exactly once when a buffer becomes ready.
bool app_control_store_telemetry(uint16_t val_r);

/* Same bounded atomic capture as store_telemetry, with raw ADC voltage (V).
 * Pass NULL for adc to capture only DAC commands.
 */
bool app_control_store_sample(uint16_t command_r, const float *adc_r);

/* Single RMS consumer only. Returns false without changing output if no
 * complete capture exists; otherwise computes RMS and releases the buffer.
 * Output pointer may be NULL. No new capture is accepted during the read. */
bool app_control_calc_rms(float *rms_r);

/* Estimated primary-equivalent compensation current from the actual DAC code.
 * MCP4922 uses denominator 4096; Vac=2*VDAC-Vref, Is=Vac/Rs.
 * Assumes 1800 compensation turns / one primary turn and unity current servo.
 * This is NOT a direct measurement of primary current while residual error
 * exists. */
static inline float IRAM_ATTR
app_control_dac_to_primary_current(uint16_t code) {
  const float voltage = 2.0f * DAC_REFERENCE_V * ((float)code / 4096.0f) -
                        CONDITIONER_REFERENCE_V;
  return voltage * (N_COIN_TURNS / R_LOAD);
}

/* Core 0 worker: consume a 100 ms capture, report phase R current DC/RMS
 * values; detailed additionally reports phase R DAC and ADC voltage statistics.
 * Same buffer ownership/return convention as calc_rms. */
bool app_control_calc_rms_report(float *r, bool detailed);
