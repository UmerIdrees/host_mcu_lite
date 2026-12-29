#include "lsm6dsl_hts221.h"
#include "stm32l475_hal_min.h"

#include <stddef.h>

/* ---- LSM6DSL (6-axis IMU, 7-bit addr 0x6A) ------------------------------ */
#define LSM6DSL_ADDR        0x6Au
#define LSM6DSL_WHO_AM_I    0x0Fu
#define LSM6DSL_CTRL1_XL    0x10u
#define LSM6DSL_CTRL2_G     0x11u
#define LSM6DSL_CTRL3_C     0x12u
#define LSM6DSL_STATUS_REG  0x1Eu
#define LSM6DSL_OUTX_L_G    0x22u

/* ---- HTS221 (Humidity & Temperature, 7-bit addr 0x5F) ------------------- */
#define HTS221_ADDR         0x5Fu
#define HTS221_WHO_AM_I     0x0Fu
#define HTS221_CTRL_REG1    0x20u
#define HTS221_HUMIDITY_OUT 0x28u
#define HTS221_TEMP_OUT     0x2Au
#define HTS221_CALIB_0      0x30u

static int16_t get_le16(const uint8_t *p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint16_t g_lsm_odr_hz = 416u;
static uint8_t g_lsm_fs_g = 2u;
static float g_accel_g_per_lsb = 0.000061f;

static bool encode_odr(uint16_t odr_hz, uint8_t *bits_out) {
  switch (odr_hz) {
    case 104u: *bits_out = 0x40u; return true;
    case 208u: *bits_out = 0x50u; return true;
    case 416u: *bits_out = 0x60u; return true;
    case 833u: *bits_out = 0x70u; return true;
    default: return false;
  }
}

static bool encode_fs(uint8_t fs_g, uint8_t *bits_out, float *scale_out) {
  /* LSM6DSL datasheet CTRL1_XL FS_XL[3:2] is non-monotonic:
   *   +/-2g  = 00b (0x00), 0.061 mg/LSB
   *   +/-16g = 01b (0x04), 0.488 mg/LSB
   *   +/-4g  = 10b (0x08), 0.122 mg/LSB
   *   +/-8g  = 11b (0x0C), 0.244 mg/LSB */
  switch (fs_g) {
    case 2u:  *bits_out = 0x00u; *scale_out = 0.000061f; return true;
    case 4u:  *bits_out = 0x08u; *scale_out = 0.000122f; return true;
    case 8u:  *bits_out = 0x0Cu; *scale_out = 0.000244f; return true;
    case 16u: *bits_out = 0x04u; *scale_out = 0.000488f; return true;
    default: return false;
  }
}

static void decode_ctrl1_xl(uint8_t reg, uint16_t *odr_out, uint8_t *fs_out) {
  if (odr_out) {
    switch (reg & 0xF0u) {
      case 0x40u: *odr_out = 104u; break;
      case 0x50u: *odr_out = 208u; break;
      case 0x60u: *odr_out = 416u; break;
      case 0x70u: *odr_out = 833u; break;
      default:    *odr_out = 0u;   break;
    }
  }
  if (fs_out) {
    switch (reg & 0x0Cu) {
      case 0x00u: *fs_out = 2u;  break;
      case 0x04u: *fs_out = 16u; break;
      case 0x08u: *fs_out = 4u;  break;
      case 0x0Cu: *fs_out = 8u;  break;
      default:    *fs_out = 0u;  break;
    }
  }
}

uint8_t lsm6dsl_init(void) {
  uint8_t who = 0u;
  if (!i2c2_read_regs(LSM6DSL_ADDR, LSM6DSL_WHO_AM_I, &who, 1u) || who != 0x6Au) {
    /* Fall back to 100 kHz Standard-mode if 400 kHz didn't ACK cleanly. */
    i2c2_set_fast_mode(false);
    who = 0u;
    if (!i2c2_read_regs(LSM6DSL_ADDR, LSM6DSL_WHO_AM_I, &who, 1u) || who != 0x6Au) {
      return 0u;
    }
  }
  /* CTRL3_C = BDU (0x40) | IF_INC (0x04) */
  if (!i2c2_write_reg(LSM6DSL_ADDR, LSM6DSL_CTRL3_C, 0x44u)) return 0u;
  if (!lsm6dsl_configure(416u, 2u)) return 0u;
  return who;
}

bool lsm6dsl_configure(uint16_t odr_hz, uint8_t fs_g) {
  uint8_t odr_bits = 0u;
  uint8_t fs_bits = 0u;
  float scale = 0.0f;
  if (!encode_odr(odr_hz, &odr_bits) || !encode_fs(fs_g, &fs_bits, &scale)) {
    return false;
  }
  uint8_t want_ctrl1 = (uint8_t)(odr_bits | fs_bits);
  if (!i2c2_write_reg(LSM6DSL_ADDR, LSM6DSL_CTRL1_XL, want_ctrl1)) return false;
  /* Keep gyro ODR synchronized at +/-250 dps (8.75 mdps/LSB). */
  if (!i2c2_write_reg(LSM6DSL_ADDR, LSM6DSL_CTRL2_G, odr_bits)) return false;
  stm32_delay_ms(20u);

  uint8_t rb = 0u;
  if (!i2c2_read_regs(LSM6DSL_ADDR, LSM6DSL_CTRL1_XL, &rb, 1u)) return false;
  if (rb != want_ctrl1) return false;

  g_lsm_odr_hz = odr_hz;
  g_lsm_fs_g = fs_g;
  g_accel_g_per_lsb = scale;
  return true;
}

bool lsm6dsl_get_cfg(uint16_t *odr_hz, uint8_t *fs_g, uint8_t *ctrl1_xl_raw) {
  uint8_t raw = 0u;
  if (!i2c2_read_regs(LSM6DSL_ADDR, LSM6DSL_CTRL1_XL, &raw, 1u)) {
    return false;
  }
  uint16_t dec_odr = 0u;
  uint8_t dec_fs = 0u;
  decode_ctrl1_xl(raw, &dec_odr, &dec_fs);
  if (odr_hz) *odr_hz = dec_odr;
  if (fs_g) *fs_g = dec_fs;
  if (ctrl1_xl_raw) *ctrl1_xl_raw = raw;
  return true;
}

bool lsm6dsl_read_sample(float out6[6]) {
  if (!out6) return false;
  uint32_t t0 = stm32_millis();
  uint8_t st = 0u;
  while ((uint32_t)(stm32_millis() - t0) < 20u) {
    if (i2c2_read_regs(LSM6DSL_ADDR, LSM6DSL_STATUS_REG, &st, 1u) && (st & 0x01u)) {
      break;
    }
  }
  uint8_t raw[12];
  if (!i2c2_read_regs(LSM6DSL_ADDR, LSM6DSL_OUTX_L_G, raw, sizeof(raw))) {
    return false;
  }
  int16_t gx = get_le16(raw + 0);
  int16_t gy = get_le16(raw + 2);
  int16_t gz = get_le16(raw + 4);
  int16_t ax = get_le16(raw + 6);
  int16_t ay = get_le16(raw + 8);
  int16_t az = get_le16(raw + 10);

  out6[0] = (float)ax * g_accel_g_per_lsb; /* g */
  out6[1] = (float)ay * g_accel_g_per_lsb;
  out6[2] = (float)az * g_accel_g_per_lsb;
  out6[3] = (float)gx * 0.00875f;  /* dps */
  out6[4] = (float)gy * 0.00875f;
  out6[5] = (float)gz * 0.00875f;
  return true;
}

typedef struct {
  bool ready;
  float h0_rh, h1_rh;
  int16_t h0_t0_out, h1_t0_out;
  float t0_c, t1_c;
  int16_t t0_out, t1_out;
} hts221_cal_t;

static hts221_cal_t g_hts_cal;

uint8_t hts221_init(void) {
  uint8_t who = 0u;
  if (!i2c2_read_regs(HTS221_ADDR, HTS221_WHO_AM_I, &who, 1u) || who != 0xBCu) {
    return 0u;
  }
  uint8_t cal[16];
  if (!i2c2_read_regs(HTS221_ADDR, (uint8_t)(HTS221_CALIB_0 | 0x80u), cal, sizeof(cal))) {
    return 0u;
  }
  g_hts_cal.h0_rh = (float)cal[0] * 0.5f;
  g_hts_cal.h1_rh = (float)cal[1] * 0.5f;
  uint16_t t0_x8 = (uint16_t)cal[2] | ((uint16_t)(cal[5] & 0x03u) << 8);
  uint16_t t1_x8 = (uint16_t)cal[3] | ((uint16_t)((cal[5] >> 2) & 0x03u) << 8);
  g_hts_cal.t0_c = (float)t0_x8 * 0.125f;
  g_hts_cal.t1_c = (float)t1_x8 * 0.125f;
  g_hts_cal.h0_t0_out = get_le16(cal + 6);
  g_hts_cal.h1_t0_out = get_le16(cal + 10);
  g_hts_cal.t0_out = get_le16(cal + 12);
  g_hts_cal.t1_out = get_le16(cal + 14);

  /* CTRL_REG1: PD=1 (active), BDU=1, ODR=01 (1 Hz) -> 0x85. */
  if (!i2c2_write_reg(HTS221_ADDR, HTS221_CTRL_REG1, 0x85u)) return 0u;
  g_hts_cal.ready = true;
  return who;
}

bool hts221_read(float *temp_c, float *rh_pct) {
  if (!g_hts_cal.ready) return false;
  uint8_t raw[4];
  if (!i2c2_read_regs(HTS221_ADDR, (uint8_t)(HTS221_HUMIDITY_OUT | 0x80u), raw, sizeof(raw))) {
    return false;
  }
  int16_t h_out = get_le16(raw + 0);
  int16_t t_out = get_le16(raw + 2);

  if (temp_c && g_hts_cal.t1_out != g_hts_cal.t0_out) {
    *temp_c = g_hts_cal.t0_c +
              ((float)(t_out - g_hts_cal.t0_out) * (g_hts_cal.t1_c - g_hts_cal.t0_c)) /
                  (float)(g_hts_cal.t1_out - g_hts_cal.t0_out);
  }
  if (rh_pct && g_hts_cal.h1_t0_out != g_hts_cal.h0_t0_out) {
    float rh = g_hts_cal.h0_rh +
               ((float)(h_out - g_hts_cal.h0_t0_out) * (g_hts_cal.h1_rh - g_hts_cal.h0_rh)) /
                   (float)(g_hts_cal.h1_t0_out - g_hts_cal.h0_t0_out);
    if (rh < 0.0f) rh = 0.0f;
    if (rh > 100.0f) rh = 100.0f;
    *rh_pct = rh;
  }
  return true;
}
