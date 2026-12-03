# Log de Migração: `esp_pr` Incremental SOGI–Tustin (Seção 4.2.3)

## Objetivo

Migrar o componente `components/esp_pr` para a realização incremental em variáveis de estado (SOGI–Tustin com *pre-warping*, Seção 4.2.3 de `docs/book.pdf`), com foco em:

- Máxima precisão numérica em aritmética `float` (32 bits) na FPU do ESP32-S3;
- Máxima performance no caminho crítico em IRAM (uso de `fmaf`, eliminação de loops redundantes fora de saturação e em `ESP_PR_TRACKING_EXTERNAL`, e *fast-path* para `correction == 0.0f`);
- Suporte unificado à forma **não compensada** ($\varphi_h = 0$, com custo zero de overhead) e **compensada em fase** ($\varphi_h \ne 0$, Eq. 4.12);
- Compatibilidade total com `components/esp_anti_windup` (sem modificar `esp_anti_windup` nem `esp_pid`).

---

## Decisões de Arquitetura

1. **Estados escalados em unidades de saída** ($p = 2 K_r \omega_c x_1$, $q = 2 K_r \omega_c x_2$):
   - Preserva integralmente os 24 bits de mantissa dos coeficientes pequenos $k_1, k_2, g$;
   - Mantém $p, q$ em unidades de saída do controlador;
   - No modo não compensado ($\varphi_h = 0$), a saída do ramo é diretamente $u_{R,h} = p[k]$ (0 instruções FP extras).
2. **Seleção sem overhead entre não compensado e compensado:**
   - `esp_pr_prepare()` calcula `model->phase_compensated` (`true` se algum ramo com $K_r > 0$ tiver `phase_lead_rad != 0.0f`).
   - Um único `if (model->phase_compensated)` fora do loop quente seleciona o caminho não compensado ou compensado.
3. **Anti-windup com projeção ortogonal pré-escalada:**
   - Pré-computa `track_p = correction_share * cp` e `track_q = correction_share * cq`, onde $c_p = \cos\varphi_h$ e $c_q = -\sin\varphi_h$.
   - Garante $\Delta u_{R,h} = (c_p^2 + c_q^2) \cdot \text{share} \cdot \text{correction} = \text{share} \cdot \text{correction}$ sem singularidade para qualquer $\varphi_h$ e sem divisão em runtime.
4. **Estabilidade de Jury sem cancelamento em `esp_pr_prepare()`:**
   - Sobre os `float` arredondados $(k_1, k_2, g)$:
     - $1 - \det(A) = g k_2 - k_1 > 0$
     - $1 - \operatorname{tr}(A) + \det(A) = -2 g k_2 > 0$
     - $1 + \operatorname{tr}(A) + \det(A) = 4 + 2 k_1 > 0$

---

## Fase 0 — Linha de Base (antes das alterações)

- `components/esp_pr/tests`: **100% PASS** (1/1)
  - Legacy coefficient-table relative RMS error: `7.6083536e-07`
  - Response 60 Hz relative RMS error: `1.5347134e-06`
  - Response 420 Hz relative RMS error: `8.1099983e-06`
  - Saturation: peak state `6103.781 -> 2941.362`; first 100 ms release energy `51705.605 -> 48455.690`
- `components/esp_anti_windup/tests`: **100% PASS** (1/1)
- `main/tests/parallel`: **100% PASS** (1/1)
- `main/tests/telemetry`: **100% PASS** (2/2)
- `main/tests/polarity`: **100% PASS** (1/1)
- Comparação numérica de referência (7200 amostras na ressonância, `float` vs. `double`, $f_s = 14{,}4\text{ kHz}$):
  - Livro $h=1$ ($60\text{ Hz}$, $\Delta f = 0{,}5\text{ Hz}$): `0,001830%` (implementação antiga) vs. `0,000216%` (incremental escalada).
  - Livro $h=11$ ($660\text{ Hz}$, $\Delta f = 0{,}5\text{ Hz}$): `0,006788%` (implementação antiga) vs. `0,001111%` (incremental escalada).

---

## Progresso das Fases

- [x] **Fase 0:** Criação deste log e levantamento da linha de base.
- [x] **Fase 1:** Atualização da API e structs em `components/esp_pr/include/esp_pr.h`.
- [x] **Fase 2:** Implementação do núcleo incremental e otimizações em `components/esp_pr/esp_pr.c`.
- [x] **Fase 3:** Atualização de `main/app_control.c`, testes (`esp_pr`, `parallel`), exemplos e `README.md`.
- [x] **Fase 4:** Execução de toda a suíte de host, build ESP-IDF, inspeção do assembly em IRAM e fechamento do log.

---

## Resultados Finais (Pós-Migração)

### Testes em host (100% PASS)

- `components/esp_pr/tests`: **100% PASS** (1/1)
  - Response `0 Hz`: `0,0077595` → **`0,0016755`** (**4,6× menor**)
  - Response `30 Hz`: `1,627e-06` → **`4,294e-07`** (**3,8× menor**)
  - Response `60 Hz`: `1,535e-06` → **`2,587e-07`** (**5,9× menor**)
  - Response `120 Hz`: `5,188e-07` → **`1,765e-07`** (**2,9× menor**)
  - Response `420 Hz`: `8,110e-06` → **`2,174e-06`** (**3,7× menor**)
  - Banda estreita do livro (`60 Hz`, $\Delta f = 0{,}5\text{ Hz}$, $f_s = 14{,}4\text{ kHz}$): erro relativo máximo `float` vs. `double` = **`0,000248%`** (< `0,001%`).
  - Resposta em frequência (magnitude e fase) e anti-windup ortogonal para ramos compensados ($\varphi = 0{,}25\text{ rad}$, $45^\circ$, $90^\circ$): **PASS**.
- `components/esp_anti_windup/tests` (sem nenhuma modificação em `esp_anti_windup`): **100% PASS** (1/1).
- `main/tests/parallel`: **100% PASS** (1/1).
- `main/tests/telemetry`: **100% PASS** (2/2).
- `main/tests/polarity`: **100% PASS** (1/1).

### Build ESP-IDF v6.0 (`esp32s3`) e inspeção do assembly

- `idf.py build`: **SUCESSO** (`esp32-esp_mcp_4922.bin`, `0x41a20` bytes, 74% livres na partição de app).
- Seção de memória: `update_impl` (`0x40378a38`), `esp_pr_update_result` (`0x40378d08`), `esp_pr_apply_tracking` (`0x40378d2c`) e `esp_pr_reset` (`0x4037aedc`) todos alocados em `.iram0.text`.
- Instruções geradas no loop quente de `update_impl`:
  - **Caminho não compensado:** 7 instruções FP nativas por ramo (`1 mul.s`, `3 madd.s`, `3 add.s`), zero chamadas a helpers `double`, zero overhead de compensação de fase.
  - **Caminho compensado:** 9 instruções FP nativas por ramo (`2 mul.s`, `4 madd.s`, `3 add.s`), zero chamadas a helpers `double`.
  - **Anti-windup (`esp_pr_apply_tracking`):** *fast-path* imediato para `correction == 0.0f`; `madd.s` nativo para `track_p`/`track_q`; única chamada externa é `memcpy` em mask ROM (`0x400011f4`).
- `git diff --check`: **sem alertas** tanto no submódulo `components/esp_pr` quanto no repositório principal.

### Validação pendente em hardware

- Medição de latência em bancada ($t_{\text{lat}}$, jitter e carga de CPU no ESP32-S3 com os 3 canais/fases ativos) permanece pendente de execução no hardware real.

