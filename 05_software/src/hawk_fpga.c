#include <stddef.h>
#include <string.h>

#include "hawk_fpga.h"
#include "hawk_acc.h"
#include "xaxidma.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xparameters.h"
#include "xtime_l.h"

#define HAWK_FPGA_DMA_ID        XPAR_AXI_DMA_0_DEVICE_ID
#define HAWK_FPGA_AXI_ADDR      XPAR_HAWK_ACC_0_S00_AXI_BASEADDR
#define HAWK_FPGA_START_OFFSET  HAWK_ACC_S00_AXI_SLV_REG0_OFFSET
#define HAWK_FPGA_VERIFY_OFFSET 0x0CU
#define HAWK_FPGA_MODE_OFFSET   0x10U
#define HAWK_FPGA_SIZE_OFFSET   0x14U
#define HAWK_FPGA_VERIFY_DONE   0x02U
#define HAWK_FPGA_VERIFY_ERROR  0x01U

#define HAWK_FPGA_INPUT_WORDS   (4U * HAWK_N_WORDS32 + 2U * HAWK_N)
#define HAWK_FPGA_X_WORDS       (2U * HAWK_N)
#define HAWK_FPGA_T_OUTPUT_WORDS (2U * HAWK_N_WORDS32)
#define HAWK_FPGA_RX_WORDS      HAWK_N
#define HAWK_FPGA_VERIFY_WORDS  (HAWK_N_WORDS32 + 3U * HAWK_N)
#ifndef HAWK_FPGA_DMA_TIMEOUT
#define HAWK_FPGA_DMA_TIMEOUT   100000000U
#endif
#ifndef HAWK_FPGA_VERIFY_TIMEOUT
#define HAWK_FPGA_VERIFY_TIMEOUT 100000000U
#endif

static XAxiDma hawk_dma;
static HawkFpgaTiming *active_timing;

void HawkFpgaSetTiming(HawkFpgaTiming *timing)
{
    active_timing = timing;
}

static XTime timing_now(void)
{
    XTime now = 0;
    if (active_timing != NULL) {
        XTime_GetTime(&now);
    }
    return now;
}

static int32_t hawk_tx_buffer[4U * (HAWK_MAX_N / 32U) + 2U * HAWK_MAX_N]
    __attribute__((aligned(64)));
static uint32_t hawk_rx_buffer[HAWK_MAX_N]
    __attribute__((aligned(64)));
static int32_t hawk_verify_tx_buffer[HAWK_MAX_N / 32U + 3U * HAWK_MAX_N]
    __attribute__((aligned(64)));

static int WaitForDma(unsigned direction)
{
    uint32_t timeout = HAWK_FPGA_DMA_TIMEOUT;

    for (;;) {
        if ((XAxiDma_IntrGetIrq(&hawk_dma, direction) &
              XAXIDMA_IRQ_ERROR_MASK) != 0U) {
            return -1;
        }
        if (!XAxiDma_Busy(&hawk_dma, direction)) {
            return 0;
        }
        if (--timeout == 0U) {
            return -1;
        }
    }
}

static void PrintPolynomialMod2(const char *name,
                                const uint32_t value[HAWK_N_WORDS32])
{
    xil_printf("%s = 0x", name);
    for (size_t i = HAWK_N_WORDS32; i > 0U; i--) {
        xil_printf("%08lx", (unsigned long)value[i - 1U]);
    }
    xil_printf("\r\n");
}

static uint32_t GetPackedBit(const uint32_t value[HAWK_N_WORDS32],
                             size_t index)
{
    return (value[index / 32U] >> (index % 32U)) & 1U;
}

/*
 * Convolución cíclica en F2[X]/(X^n + 1). En característica 2,
 * X^n + 1 y X^n - 1 producen el mismo plegado de coeficientes.
 */
static void PolyMulMod2Packed(const uint32_t a[HAWK_N_WORDS32],
                              const uint32_t b[HAWK_N_WORDS32],
                              uint32_t result[HAWK_N_WORDS32])
{
    memset(result, 0, HAWK_N_WORDS32 * sizeof(uint32_t));

    for (size_t i = 0U; i < HAWK_N; i++) {
        uint32_t acc = 0U;

        for (size_t j = 0U; j < HAWK_N; j++) {
            size_t b_index = (i + HAWK_N - j) % HAWK_N;
            acc ^= GetPackedBit(a, j) & GetPackedBit(b, b_index);
        }
        result[i / 32U] |= acc << (i % 32U);
    }
}

static void PackCoefficientParity(const int32_t input[HAWK_N],
                                  uint32_t output[HAWK_N_WORDS32])
{
    memset(output, 0, HAWK_N_WORDS32 * sizeof(uint32_t));

    for (size_t i = 0U; i < HAWK_N; i++) {
        output[i / 32U] |= ((uint32_t)input[i] & 1U) << (i % 32U);
    }
}

static void CalculateTReference(
    const uint32_t h0[HAWK_N_WORDS32],
    const uint32_t h1[HAWK_N_WORDS32],
    const uint32_t F_mod2[HAWK_N_WORDS32],
    const uint32_t G_mod2[HAWK_N_WORDS32],
    const int32_t f[HAWK_N],
    const int32_t g[HAWK_N],
    uint32_t t0[HAWK_N_WORDS32],
    uint32_t t1[HAWK_N_WORDS32])
{
    uint32_t f_mod2[HAWK_N_WORDS32];
    uint32_t g_mod2[HAWK_N_WORDS32];
    uint32_t product[HAWK_N_WORDS32];

    PackCoefficientParity(f, f_mod2);
    PackCoefficientParity(g, g_mod2);

    PolyMulMod2Packed(h0, f_mod2, t0);
    PolyMulMod2Packed(h1, F_mod2, product);
    for (size_t i = 0U; i < HAWK_N_WORDS32; i++) {
        t0[i] ^= product[i];
    }

    PolyMulMod2Packed(h0, g_mod2, t1);
    PolyMulMod2Packed(h1, G_mod2, product);
    for (size_t i = 0U; i < HAWK_N_WORDS32; i++) {
        t1[i] ^= product[i];
    }
}

static void VerifyT(const uint32_t received_t0[HAWK_N_WORDS32],
                    const uint32_t received_t1[HAWK_N_WORDS32],
                    const uint32_t expected_t0[HAWK_N_WORDS32],
                    const uint32_t expected_t1[HAWK_N_WORDS32])
{
    int t0_ok = memcmp(received_t0, expected_t0,
                       HAWK_N_WORDS32 * sizeof(uint32_t)) == 0;
    int t1_ok = memcmp(received_t1, expected_t1,
                       HAWK_N_WORDS32 * sizeof(uint32_t)) == 0;

    xil_printf("DMA verification: t0 %s, t1 %s\r\n",
               t0_ok ? "OK" : "FAIL",
               t1_ok ? "OK" : "FAIL");

    if (!t0_ok) {
        PrintPolynomialMod2("expected_t0", expected_t0);
    }
    if (!t1_ok) {
        PrintPolynomialMod2("expected_t1", expected_t1);
    }
}

static void BuildInputBuffer(const uint32_t h0[HAWK_N_WORDS32],
                             const uint32_t h1[HAWK_N_WORDS32],
                             const uint32_t F_mod2[HAWK_N_WORDS32],
                             const uint32_t G_mod2[HAWK_N_WORDS32],
                             const int32_t f[HAWK_N],
                             const int32_t g[HAWK_N])
{
    size_t offset = 0U;

    memcpy(hawk_tx_buffer + offset, h0, HAWK_N_WORDS32 * sizeof(uint32_t));
    offset += HAWK_N_WORDS32;
    memcpy(hawk_tx_buffer + offset, h1, HAWK_N_WORDS32 * sizeof(uint32_t));
    offset += HAWK_N_WORDS32;
    memcpy(hawk_tx_buffer + offset, F_mod2, HAWK_N_WORDS32 * sizeof(uint32_t));
    offset += HAWK_N_WORDS32;
    memcpy(hawk_tx_buffer + offset, G_mod2, HAWK_N_WORDS32 * sizeof(uint32_t));
    offset += HAWK_N_WORDS32;
    memcpy(hawk_tx_buffer + offset, f, HAWK_N * sizeof(int32_t));
    offset += HAWK_N;
    memcpy(hawk_tx_buffer + offset, g, HAWK_N * sizeof(int32_t));
}

int HawkFpgaInit(void)
{
    XAxiDma_Config *config;
    int status;

    config = XAxiDma_LookupConfig(HAWK_FPGA_DMA_ID);
    if (config == NULL) {
        return -1;
    }

    status = XAxiDma_CfgInitialize(&hawk_dma, config);
    if (status != XST_SUCCESS) {
        return -2;
    }
    return 0;
}

int HawkFpgaSendX(const int32_t x0[HAWK_N],
                  const int32_t x1[HAWK_N])
{
    const size_t transfer_bytes =
        HAWK_FPGA_X_WORDS * sizeof(hawk_tx_buffer[0]);
    int status;

    if (x0 == NULL || x1 == NULL) {
        return -1;
    }

    memcpy(hawk_tx_buffer, x0, HAWK_N * sizeof(*x0));
    memcpy(hawk_tx_buffer + HAWK_N, x1, HAWK_N * sizeof(*x1));
    Xil_DCacheFlushRange((UINTPTR)hawk_tx_buffer, transfer_bytes);

    /* Rearma la entrada AXI Stream para este segundo paquete DMA. */
    XTime start = timing_now();
    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_START_OFFSET, 1U);

    status = XAxiDma_SimpleTransfer(&hawk_dma,
                                    (UINTPTR)hawk_tx_buffer,
                                    transfer_bytes,
                                    XAXIDMA_DMA_TO_DEVICE);
    if (status != XST_SUCCESS) {
        return -2;
    }

    if (WaitForDma(XAXIDMA_DMA_TO_DEVICE) != 0) {
        return -3;
    }
    if (active_timing) {
        active_timing->tx_ticks += timing_now() - start;
    }

    return 0;
}

int HawkFpgaReceiveS1(int32_t s1[HAWK_N])
{
    int status;

    if (s1 == NULL) {
        return -1;
    }

    Xil_DCacheInvalidateRange((UINTPTR)hawk_rx_buffer,
                              (HAWK_FPGA_RX_WORDS * sizeof(hawk_rx_buffer[0])));

    XTime start = timing_now();
    status = XAxiDma_SimpleTransfer(&hawk_dma,
                                    (UINTPTR)hawk_rx_buffer,
                                    (HAWK_FPGA_RX_WORDS * sizeof(hawk_rx_buffer[0])),
                                    XAXIDMA_DEVICE_TO_DMA);
    if (status != XST_SUCCESS) {
        return -2;
    }

    if (WaitForDma(XAXIDMA_DEVICE_TO_DMA) != 0) {
        return -3;
    }
    if (active_timing) {
        active_timing->rx_ticks += timing_now() - start;
    }

    Xil_DCacheInvalidateRange((UINTPTR)hawk_rx_buffer,
                              (HAWK_FPGA_RX_WORDS * sizeof(hawk_rx_buffer[0])));
    memcpy(s1, hawk_rx_buffer, HAWK_N * sizeof(*s1));

    return 0;
}

int HawkFpgaCalculateT(const uint32_t h0[HAWK_N_WORDS32],
                       const uint32_t h1[HAWK_N_WORDS32],
                       const uint32_t F_mod2[HAWK_N_WORDS32],
                       const uint32_t G_mod2[HAWK_N_WORDS32],
                       const int32_t f[HAWK_N],
                       const int32_t g[HAWK_N],
                       uint32_t t0[HAWK_N_WORDS32],
                       uint32_t t1[HAWK_N_WORDS32])
{
    int status;
    uint32_t expected_t0[HAWK_N_WORDS32];
    uint32_t expected_t1[HAWK_N_WORDS32];

    if (h0 == NULL || h1 == NULL || F_mod2 == NULL || G_mod2 == NULL ||
        f == NULL || g == NULL || t0 == NULL || t1 == NULL) {
        return -1;
    }
    status = HawkFpgaInit();
    if (status != 0) {
        return status;
    }

    if (XAxiDma_HasSg(&hawk_dma)) {
        return -3;
    }

    /* La operacion anterior puede haber sido una verificacion. */
    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_MODE_OFFSET, 0U);
    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_SIZE_OFFSET, HAWK_N);

    BuildInputBuffer(h0, h1, F_mod2, G_mod2, f, g);
    Xil_DCacheFlushRange((UINTPTR)hawk_tx_buffer, (HAWK_FPGA_INPUT_WORDS * sizeof(hawk_tx_buffer[0])));
    Xil_DCacheInvalidateRange(
        (UINTPTR)hawk_rx_buffer,
        HAWK_FPGA_T_OUTPUT_WORDS * sizeof(hawk_rx_buffer[0]));

    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_START_OFFSET, 1U);

    XTime start = timing_now();
    /* Preparar primero MM2S para enviar las entradas a la FPGA. */
    status = XAxiDma_SimpleTransfer(&hawk_dma,
                                    (UINTPTR)hawk_tx_buffer,
                                    (HAWK_FPGA_INPUT_WORDS * sizeof(hawk_tx_buffer[0])),
                                    XAXIDMA_DMA_TO_DEVICE);
    if (status != XST_SUCCESS) {
        return -4;
    }

    /* Preparar S2MM antes de arrancar el cálculo y generar TVALID. */
    status = XAxiDma_SimpleTransfer(&hawk_dma,
                                    (UINTPTR)hawk_rx_buffer,
                                    HAWK_FPGA_T_OUTPUT_WORDS *
                                        sizeof(hawk_rx_buffer[0]),
                                    XAXIDMA_DEVICE_TO_DMA);
    if (status != XST_SUCCESS) {
        return -5;
    }

    if (WaitForDma(XAXIDMA_DMA_TO_DEVICE) != 0) {
        return -6;
    }
    XTime tx_done = timing_now();
    if (WaitForDma(XAXIDMA_DEVICE_TO_DMA) != 0) {
        return -7;
    }
    if (active_timing) {
        active_timing->tx_ticks += tx_done - start;
        active_timing->rx_ticks += timing_now() - tx_done;
    }

    Xil_DCacheInvalidateRange(
        (UINTPTR)hawk_rx_buffer,
        HAWK_FPGA_T_OUTPUT_WORDS * sizeof(hawk_rx_buffer[0]));
    memcpy(t0, hawk_rx_buffer, HAWK_N_WORDS32 * sizeof(uint32_t));
    memcpy(t1, hawk_rx_buffer + HAWK_N_WORDS32,
           HAWK_N_WORDS32 * sizeof(uint32_t));

    PrintPolynomialMod2("t0", t0);
    PrintPolynomialMod2("t1", t1);

    CalculateTReference(h0, h1, F_mod2, G_mod2, f, g,
                        expected_t0, expected_t1);
    VerifyT(t0, t1, expected_t0, expected_t1);

    return 0;
}

/* Keep the public verification return codes while exposing transport failures. */
static int VerifyTransportError(int status, const char *stage)
{
    xil_printf("HawkFpgaVerify: error %d (%s)\r\n", status, stage);
    return status;
}

int HawkFpgaVerify(const uint32_t h0[HAWK_N_WORDS32],
                   const int32_t q00[HAWK_N],
                   const int32_t q01[HAWK_N],
                   const int32_t w1[HAWK_N],
                   uint32_t *error)
{
    size_t offset = 0U;
    uint32_t timeout = HAWK_FPGA_VERIFY_TIMEOUT;
    uint32_t last_status = 0U;

    if (error == NULL) {
        return VerifyTransportError(-1, "invalid arguments");
    }
    *error = 1U;
    if (h0 == NULL || q00 == NULL || q01 == NULL || w1 == NULL) {
        return VerifyTransportError(-1, "invalid arguments");
    }
    if (HawkFpgaInit() != 0 || XAxiDma_HasSg(&hawk_dma)) {
        return VerifyTransportError(-2, "DMA initialization or scatter-gather configuration");
    }
    // if (XAxiDma_Busy(&hawk_dma, XAXIDMA_DMA_TO_DEVICE) ||
    //     XAxiDma_Busy(&hawk_dma, XAXIDMA_DEVICE_TO_DMA)) {
    //     return VerifyTransportError(-3, "DMA still busy before verification");
    // }

    memcpy(hawk_verify_tx_buffer, h0, HAWK_N_WORDS32 * sizeof(*h0));
    offset += HAWK_N_WORDS32;
    memcpy(hawk_verify_tx_buffer + offset, q00, HAWK_N * sizeof(*q00));
    offset += HAWK_N;
    memcpy(hawk_verify_tx_buffer + offset, q01, HAWK_N * sizeof(*q01));
    offset += HAWK_N;
    memcpy(hawk_verify_tx_buffer + offset, w1, HAWK_N * sizeof(*w1));
    Xil_DCacheFlushRange((UINTPTR)hawk_verify_tx_buffer, (HAWK_FPGA_VERIFY_WORDS * sizeof(hawk_verify_tx_buffer[0])));

    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_MODE_OFFSET, 1U);
    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_SIZE_OFFSET, HAWK_N);
    /* Start captura el tamano y borra el resultado anterior en el RTL. */
    XTime start = timing_now();
    HAWK_ACC_mWriteReg(HAWK_FPGA_AXI_ADDR, HAWK_FPGA_START_OFFSET, 1U);
    if (XAxiDma_SimpleTransfer(&hawk_dma, (UINTPTR)hawk_verify_tx_buffer,
                               (HAWK_FPGA_VERIFY_WORDS * sizeof(hawk_verify_tx_buffer[0])),
                               XAXIDMA_DMA_TO_DEVICE) != XST_SUCCESS) {
        return VerifyTransportError(-4, "MM2S transfer could not start");
    }
    if (WaitForDma(XAXIDMA_DMA_TO_DEVICE) != 0) {
        return VerifyTransportError(-5, "MM2S transfer error or timeout");
    }

    XTime tx_done = timing_now();
    while (timeout-- != 0U) {
        const uint32_t status = HAWK_ACC_mReadReg(HAWK_FPGA_AXI_ADDR,
                                                 HAWK_FPGA_VERIFY_OFFSET);
        last_status = status;
        if ((status & HAWK_FPGA_VERIFY_DONE) != 0U) {
            *error = status & HAWK_FPGA_VERIFY_ERROR;
            if (active_timing) {
                active_timing->tx_ticks += tx_done - start;
                active_timing->done_ticks += timing_now() - tx_done;
            }
            return 0;
        }
    }
    xil_printf("HawkFpgaVerify: last status=0x%08lx, n=%lu\r\n",
               (unsigned long)last_status, (unsigned long)HAWK_N);
    return VerifyTransportError(-6, "timeout waiting for FPGA verification result");
}
