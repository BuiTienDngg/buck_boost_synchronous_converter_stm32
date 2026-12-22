#include "psu_app.h"
#include "psu_remote.h"
#include "usbd_cdc_if.h"
#include "usb_device.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

extern ADC_HandleTypeDef hadc1, hadc2;
extern TIM_HandleTypeDef htim1, htim2, htim3, htim4;
extern USBD_HandleTypeDef hUsbDeviceFS;
static PsuControl control;
static PsuModes modes;
static PsuMenu menu;
static uint16_t adc_dma[2u * PSU_ADC_MEAN_FRAMES * 3u];
/* DMA producer publishes one mean of four scans. TIM4 consumes the newest
   complete mean; it never polls ADC or rebuilds averages from DMA memory. */
static volatile struct { uint16_t vout, current, vin; uint32_t sequence; } adc_mean;
static uint32_t adc_consumed;
static volatile uint32_t request, request_v = 5000, request_i = 1000;
static volatile uint32_t heartbeat, rx_head, rx_tail;
static uint8_t rx_ring[2048];
static volatile uint8_t rx_overflow, rx_reset, query_log, cancel_remote_on;
static char rx_line[1024];
static unsigned rx_length;
static uint8_t rx_discard;
static PsuRemoteCommand remote;
static volatile uint8_t remote_phase; /* 0 free, 1 queued, 2 reply, 3 Flash save */
static const char *remote_error;
static uint32_t settings_revision, rx_drops;
static volatile uint32_t rx_epoch;
static PsuView view;
/* LCD can service USB/buttons while drawing: keep its snapshot out of the
   nested foreground/USB call stack, with room for TIM4 and DMA preemption. */
static PsuView display_view;
static volatile uint32_t last_ui;
static uint32_t last_log, max_cycles, usb_drops;
static uint32_t max_display_ms, last_heartbeat;
static uint8_t display_active;
static uint32_t timing_sources, timing_value;
static volatile uint16_t temp_adc;
static uint16_t encoder_old;
static int32_t encoder_remainder;
static uint16_t encoder_candidate;
static uint32_t encoder_changed_ms, encoder_window_ms;
static uint8_t encoder_pending;
static void encoder_reset(void) {
  encoder_old = encoder_candidate = (uint16_t)TIM2->CNT;
  encoder_remainder = 0;
  encoder_pending = 0;
}
/* Let reversible contact bounce cancel in the hardware counter before
   publishing a detent. Bound latency while turning continuously. */
static int16_t encoder_delta(uint32_t now) {
  uint16_t value = (uint16_t)TIM2->CNT;
  if (value != encoder_candidate) {
    encoder_candidate = value;
    encoder_changed_ms = now;
    if (!encoder_pending) encoder_window_ms = now;
    encoder_pending = 1;
  }
  if (!encoder_pending) return 0;
  if (now - encoder_changed_ms < PSU_ENCODER_SETTLE_MS &&
      now - encoder_window_ms < PSU_ENCODER_MAX_WAIT_MS) return 0;
  int16_t delta = (int16_t)(encoder_candidate - encoder_old);
  encoder_old = encoder_candidate;
  encoder_pending = 0;
  return delta;
}
static uint8_t edit_current, voltage_digit, current_digit, selected_preset, save_pending, saved_notice;
static uint8_t tx_buffer[2304];
static const uint16_t meter_periods[]={500,100,20};
static uint8_t meter_rate=1;
static uint32_t last_meter;
static uint32_t tx_length;
static struct {
  uint32_t started, last_pulse, window, pulses;
  float initial_v, window_v;
  uint16_t ticks;
  volatile uint8_t state;
  uint8_t fired;
} discharge;
static volatile uint8_t discharge_timer;
static volatile uint8_t heater_on;
static uint32_t heater_rises;
static volatile uint32_t heater_until;
/* Bounded commissioning command only; normal remote ON remains locked in
   SOLDER. The independent heater/IWDG watchdogs remain fully active. */
static uint32_t remote_heat_until;
static uint16_t remote_heat_target;
static uint8_t remote_heat_active;
#define OC_MASK (TIM_CCMR1_OC1M | TIM_CCMR1_OC2M)
#define OC_LOW (TIM_OCMODE_FORCED_INACTIVE | (TIM_OCMODE_FORCED_INACTIVE << 8))
static uint32_t soft_off_ms;
#define LAB_TRANSFER_LOW_V 0.3f
#define LAB_TRANSFER_SETTLE_MS 20u
#define LAB_TRANSFER_TIMEOUT_MS 10000u
static int select_mode_now(uint8_t mode);
static void solder_lab_poll(void);
/* Must be called with interrupts masked, or from a higher-priority emergency
   ISR. Forced low precedes clearing OPM: no stopped PWM2 may start repeating. */
static void discharge_restore_timer(void) {
  if (!discharge_timer) return;
  TIM1->CCMR1 = (TIM1->CCMR1 & ~OC_MASK) | OC_LOW;
  TIM1->CR1 &= ~(TIM_CR1_CEN | TIM_CR1_OPM | TIM_CR1_UDIS);
  TIM1->CCR1 = TIM1->CCR2 = 0;
  TIM1->EGR = TIM_EGR_UG;
  TIM1->CR1 |= TIM_CR1_CEN;
  discharge_timer = 0;
}
static void discharge_stop(uint8_t state) {
  discharge.state = state;
  discharge_restore_timer();
}

static uint32_t lock(void) { uint32_t p = __get_PRIMASK(); __disable_irq(); return p; }
static void unlock(uint32_t p) { __set_PRIMASK(p); }
static void timing_record(uint32_t source,uint32_t value){
  uint32_t key=lock();
  if(!timing_sources)timing_value=value;
  timing_sources|=source;
  unlock(key);
}
/* Relay selects the mode independently of STOP/fault; PWM shutdown is separate. */
static __attribute__((noinline)) void solder_relay(uint8_t on){
  (void)on;
  HAL_GPIO_WritePin(GPIOC,GPIO_PIN_15,modes.mode==PSU_MODE_SOLDER?GPIO_PIN_SET:GPIO_PIN_RESET);
}
/* Shared shutdown paths stay out of line to fit the C8's 62 KiB image. */
static __attribute__((noinline)) void heater_off(void){
  heater_on=0;
  /* Active HIGH heater: GPIO LOW is OFF, even if SPI1 owns the AF mux.
     Latch LOW first; then detach PA6 from alternate-function peripherals. */
  HAL_GPIO_WritePin(HEATER_GPIO_Port,HEATER_Pin,GPIO_PIN_RESET);
  GPIOB->CRH=(GPIOB->CRH&~(15u<<4))|(2u<<4);
  TIM4->CCER&=~TIM_CCER_CC4P;
  TIM4->CCMR2=(TIM4->CCMR2&~TIM_CCMR2_OC4M)|(TIM_OCMODE_FORCED_INACTIVE<<8);
  TIM4->CCR4=0;TIM4->EGR=TIM_EGR_UG;
}
static __attribute__((noinline)) void gate_shutdown(void) {
  /* Original wiring: PA10 drives the two active-LOW IR2184 shutdown pins. */
  GPIOA->BRR=SD_Pin;
  heater_off();
  TIM1->CCMR1=(TIM1->CCMR1&~OC_MASK)|OC_LOW;
  TIM1->CCR1=TIM1->CCR2=0;
  TIM1->BDTR |= TIM_BDTR_OSSI | TIM_BDTR_OSSR;
  TIM1->BDTR &= ~TIM_BDTR_MOE;
}
__attribute__((noinline)) void PsuApp_EmergencyOff(void) {
  /* An explicitly requested transfer may leave an already latched fault
     only after a fresh low-voltage confirmation. Any new fault cancels it. */
  if(!control.fault || (control.fault&~modes.lab_request_fault)){
    modes.lab_pending=0;modes.lab_low_ms=0;
  }
  gate_shutdown();
  solder_relay(0);
  if (discharge.state == PSU_D_WAIT || discharge.state == PSU_D_ACTIVE) discharge_stop(PSU_D_ABORTED);
}
/* Hardware heater PWM must stop even if the TIM4 interrupt stops arriving.
   SysTick runs independently; the IWDG covers a fully stalled CPU/IRQ mask. */
void PsuApp_SysTick(void){
  if(!heater_on)return;
  uint32_t key=lock();
  if(heater_on && (int32_t)(HAL_GetTick()-heater_until)>=0){
    timing_record(PSU_TIMING_HEATER,HAL_GetTick()-heater_until);
    control.fault|=PSU_F_TIMING;control.enabled=0;PsuApp_EmergencyOff();
  }
  unlock(key);
}
static void discharge_arm(uint32_t now) {
  if(modes.mode!=PSU_MODE_LAB || modes.discharge_inhibit)return;
  if ((!PSU_DISCHARGE_ENABLED || !control.settings.discharge_enabled) || PSU_LOW_SIDE_TEST) return;
  discharge_stop(PSU_D_WAIT);
  discharge.started = discharge.last_pulse = discharge.window = now;
  discharge.initial_v = discharge.window_v = control.vout_raw;
  discharge.pulses = 0; discharge.ticks = 0; discharge.fired = 0;
}
/* Keep closed-loop PWM during a normal, loaded LAB shutdown. Once
   forward current disappears the board cannot regulate reverse current. */
static __attribute__((noinline)) void stop_output(uint8_t immediate)
{
  uint8_t was_enabled = control.enabled;
  /* A further OFF cancels a queued routing change and stops the source.
     The automatic end of the ramp below stops the source directly instead. */
  if(modes.lab_pending){modes.lab_pending=0;modes.lab_low_ms=0;immediate=1;}
  if(modes.mode==PSU_MODE_SOLDER){
    heater_off();
    modes.solder_request=modes.solder_on=0;
    modes.solder.duty=modes.solder.command=modes.solder.slew_duty=0;
    modes.solder.phase=PSU_SOL_OFF;
  }
  if (!immediate && !control.soft_off && was_enabled &&
      (modes.mode==PSU_MODE_LAB || modes.mode==PSU_MODE_SOLDER) &&
      !control.fault && !control.precharge_hold && control.vout_raw>LAB_TRANSFER_LOW_V) {
    control.soft_off=1;soft_off_ms=HAL_GetTick();
    if(control.reference_v>control.vout_raw)control.reference_v=control.vout_raw;
    return;
  }

  PsuModes_Stop(&modes, &control);
  if (was_enabled && !control.fault && !immediate)
    discharge_arm(HAL_GetTick());
}
/* A running LAB downstep stays in closed-loop PWM. The startup
   precharge hold still applies when enabling an already charged output. */
static void apply_setpoint(float volts,float amps){
  if(control.soft_off)return;
  float old=control.voltage_set;
  Psu_Setpoint(&control,volts,amps);
  if(modes.mode==PSU_MODE_LAB && control.enabled && control.voltage_set<old){
    if(control.precharge_hold)control.reference_v=control.voltage_set;
    control.precharge_hold=0;
  }
}
/* Called inside the locked actuator only. No software wait controls gate ON
   time. PWM2 ends LOW at the OPM update, even if TIM4 stops running. */
static int discharge_actuator(uint32_t now) {
  uint32_t ticks;
  if (discharge.state != PSU_D_ACTIVE) return 0;
  if (control.vout_raw <= control.settings.discharge_stop) { discharge_stop(PSU_D_DONE); return 0; }
  if (control.vout_raw >= PSU_OUTPUT_OVP_ABS_V || control.vout_raw > discharge.initial_v + 0.3f) {
    discharge_stop(PSU_D_RISING); return 0;
  }
  if (now - discharge.started >= (uint32_t)control.settings.discharge_timeout || discharge.pulses >= PSU_DISCHARGE_MAX_PULSES) {
    discharge_stop(PSU_D_TIMEOUT); return 0;
  }
  if (now - discharge.window >= PSU_DISCHARGE_PROGRESS_MS) {
    if (control.vout_raw > discharge.window_v - 0.05f) { discharge_stop(PSU_D_NO_DROP); return 0; }
    discharge.window_v = control.vout_raw; discharge.window = now;
  }
  if (now - discharge.last_pulse < (uint32_t)control.settings.discharge_interval) return discharge_timer;
  if (discharge_timer && (TIM1->CR1 & TIM_CR1_CEN)) {
    /* One 40 us timer period must complete before the next 20 ms slot. */
    timing_record(PSU_TIMING_DISCHARGE_WAIT,now-discharge.last_pulse);
    control.fault |= PSU_F_TIMING; Psu_Disable(&control); PsuApp_EmergencyOff(); return 1;
  }
  if (TIM1->PSC != 0 || TIM1->ARR != PSU_PWM_PERIOD ||
      (TIM1->CR1 & (TIM_CR1_DIR | TIM_CR1_CMS))) {
    timing_record(PSU_TIMING_DISCHARGE_CONFIG,TIM1->CR1);
    control.fault |= PSU_F_TIMING; Psu_Disable(&control); PsuApp_EmergencyOff(); return 1;
  }
  /* delta-I = Vout*t/L; nominal 1 A, truncated down, hard cap 20 us.
     2 us minimum is adequate for the driver's propagation delay. */
  ticks = (uint32_t)(PSU_INDUCTANCE_H * control.settings.discharge_peak * 72000000.0f / control.vout_raw);
  if (ticks > (uint32_t)control.settings.discharge_on_us * 72u) ticks = (uint32_t)control.settings.discharge_on_us * 72u;
  if (ticks < 144u) ticks = 144u;
  TIM1->CCMR1 = (TIM1->CCMR1 & ~OC_MASK) | OC_LOW;
  TIM1->CR1 &= ~(TIM_CR1_CEN | TIM_CR1_UDIS);
  TIM1->CR1 |= TIM_CR1_OPM;
  TIM1->RCR = 0; /* EXACTLY one pulse, no repetition counter extension. */
  TIM1->CCR1 = 0; TIM1->CCR2 = PSU_PWM_PERIOD + 1u - ticks;
  TIM1->EGR = TIM_EGR_UG;
  TIM1->CCMR1 = (TIM1->CCMR1 & ~OC_MASK) | TIM_OCMODE_FORCED_INACTIVE | (TIM_OCMODE_PWM2 << 8);
  discharge_timer = 1; discharge.fired = 1;
  discharge.last_pulse = now; discharge.ticks = (uint16_t)ticks; ++discharge.pulses;
  TIM1->BDTR |= TIM_BDTR_MOE;
  GPIOA->BSRR=SD_Pin;
  TIM1->CR1 |= TIM_CR1_CEN;
  return 1;
}
static void actuator(void) {
  uint32_t key = lock();
  const uint32_t mode_mask = TIM_CCMR1_OC1M | TIM_CCMR1_OC2M;
  const uint32_t inactive = TIM_OCMODE_FORCED_INACTIVE | (TIM_OCMODE_FORCED_INACTIVE << 8);
  const uint32_t pwm = TIM_OCMODE_PWM1 | (TIM_OCMODE_PWM1 << 8);
  uint8_t heat_ok=modes.mode==PSU_MODE_SOLDER && control.enabled && modes.solder.phase==PSU_SOL_RUN &&
    modes.solder_request && !modes.solder.error && modes.solder.valid;
  if(!heat_ok || modes.solder.duty<=0)heater_off();
  if (control.fault || control.config_errors || !control.initialized ||
      control.adc_age_ms >= 3 || control.temp_age_ms >= 200 || !control.temp_valid ||
      (!(TIM1->CR1 & TIM_CR1_CEN) && !discharge_timer)) PsuApp_EmergencyOff();
  else if(modes.mode==PSU_MODE_DUTY && (!control.enabled || !control.manual_duty_pm)){
    gate_shutdown();
  }
  else if((modes.mode==PSU_MODE_SOLDER || modes.mode==PSU_MODE_CHARGE) && !control.enabled) {
    gate_shutdown();
  }
  else if ((!control.enabled || PSU_LOW_SIDE_TEST) && control.ready_ms < 100) {
    /* A normal OFF may need 100 ms for load current to settle before the
       first shot. Preserve only WAIT; loss of health during ACTIVE aborts. */
    if (discharge.state == PSU_D_ACTIVE) PsuApp_EmergencyOff();
    else gate_shutdown();
    if (discharge.state == PSU_D_WAIT && HAL_GetTick() - discharge.started >= (uint32_t)control.settings.discharge_timeout)
      discharge_stop(PSU_D_TIMEOUT);
  }
  else if (PSU_DISCHARGE_ENABLED && modes.mode!=PSU_MODE_VOLTMETER && discharge_actuator(HAL_GetTick())) { /* Hardware one-shot or its low-side decay interval. */ }
  else if (modes.mode==PSU_MODE_VOLTMETER || PSU_LOW_SIDE_TEST || !control.enabled || control.duty_buck <= 0.0f) {
    /* Force BOTH IN pins low immediately, even if a nonzero compare is still
       active in the PWM preload registers. Keep low sides ON in normal OFF
       and zero-command RUN. The emergency path above disables /SD and heater. */
    if ((TIM1->CCMR1 & mode_mask) != inactive || TIM1->CCR1 || TIM1->CCR2) {
      TIM1->CCMR1 = (TIM1->CCMR1 & ~mode_mask) | inactive;
      TIM1->CCR1 = TIM1->CCR2 = 0;
      TIM1->EGR = TIM_EGR_UG;
    }
    TIM1->BDTR |= TIM_BDTR_MOE;
    GPIOA->BSRR=SD_Pin;
  }
  else {
    uint32_t buck = (uint32_t)(control.duty_buck * (PSU_PWM_PERIOD + 1));
    uint32_t boost = (uint32_t)(control.duty_boost_ho * (PSU_PWM_PERIOD + 1));
    if ((TIM1->CCMR1 & mode_mask) != pwm || !(TIM1->BDTR & TIM_BDTR_MOE)) {
      /* Restart from driven-low inputs. Load both compares before restoring
         PWM1, so the first pulse cannot use a stale preloaded command. */
      TIM1->CCMR1 = (TIM1->CCMR1 & ~mode_mask) | inactive;
      TIM1->CCR1 = buck; TIM1->CCR2 = boost;
      TIM1->EGR = TIM_EGR_UG;
      TIM1->CCMR1 = (TIM1->CCMR1 & ~mode_mask) | pwm;
    } else {
      /* Prevent a timer update between the two preload writes. Both new
         duties take effect together at the next natural PWM update. */
      uint32_t cr1 = TIM1->CR1;
      TIM1->CR1 = cr1 | TIM_CR1_UDIS;
      TIM1->CCR1 = buck; TIM1->CCR2 = boost;
      TIM1->CR1 = cr1;
    }
    TIM1->BDTR |= TIM_BDTR_MOE;
    GPIOA->BSRR=SD_Pin;
  }
  if(modes.mode==PSU_MODE_SOLDER && modes.solder_on && !control.fault && !control.config_errors && control.initialized && control.adc_age_ms<3 && control.temp_valid && control.temp_age_ms<200 && (TIM1->CR1&TIM_CR1_CEN)){
    solder_relay(1);
    if(control.enabled && modes.solder.phase==PSU_SOL_RUN && modes.solder.valid &&
       !modes.solder.error && modes.solder_request && modes.solder.duty>0 && (TIM1->BDTR&TIM_BDTR_MOE)){
      /* PA6 is TIM3_CH1. Renew the independent PWM watchdog every PID tick. */
      if(!heater_on)++heater_rises;
      heater_until=HAL_GetTick()+2u;heater_on=1;
      uint32_t compare=(uint32_t)(modes.solder.duty*(PSU_HEATER_PWM_PERIOD+1u)+0.5f);
      if(compare>(uint32_t)((PSU_HEATER_PWM_PERIOD+1u)*control.settings.solder_duty_max*0.01f))compare=(uint32_t)((PSU_HEATER_PWM_PERIOD+1u)*control.settings.solder_duty_max*0.01f);
      if(compare>(PSU_HEATER_PWM_PERIOD+1u)*PSU_SOLDER_HARD_MAX_PM/1000u)compare=(PSU_HEATER_PWM_PERIOD+1u)*PSU_SOLDER_HARD_MAX_PM/1000u;
      TIM4->CCER&=~TIM_CCER_CC4P; /* PWM1 non-inverted: CCR counts heater-ON HIGH time. */
      TIM4->CCR4=compare;
      if((TIM4->CCMR2&TIM_CCMR2_OC4M)!=(TIM_OCMODE_PWM1<<8)){
        TIM4->EGR=TIM_EGR_UG;
        TIM4->CCMR2=(TIM4->CCMR2&~TIM_CCMR2_OC4M)|(TIM_OCMODE_PWM1<<8);
      }
      GPIOB->CRH=(GPIOB->CRH&~(15u<<4))|(11u<<4);
    }
  }else solder_relay(0);
  HAL_GPIO_WritePin(GPIOC, GPIO_PIN_13, ((control.enabled || modes.solder_request) != PSU_LED_ACTIVE_LOW) ? GPIO_PIN_SET : GPIO_PIN_RESET);
  unlock(key);
}
/* ADC2 injected PA3 leaves the continuous PA0 NTC conversion and ADC1 DMA
   untouched. One asynchronous conversion per ms, only after 2 ms heater OFF.
   Poll JEOC; never wait for ADC in the 1 kHz control ISR. */
static void solder_adc(uint32_t now){
  static uint32_t quiet_ms;
  static uint8_t was_quiet,pending;
  /* Keep PA3 observable in LAB, SOLDER OFF and latched fault states too. */
  uint8_t quiet=!heater_on;
  if(!quiet){was_quiet=pending=0;ADC2->SR &= ~ADC_SR_JEOC;return;}
  if(!was_quiet){quiet_ms=now;was_quiet=1;pending=0;ADC2->SR &= ~ADC_SR_JEOC;}
  if(now-quiet_ms<2)return;
  if(ADC2->SR&ADC_SR_JEOC){
    uint16_t raw=(uint16_t)ADC2->JDR1;ADC2->SR &= ~ADC_SR_JEOC;
    if(pending)PsuSolder_Sample(&modes,raw,now);
    pending=0;
    if(modes.mode==PSU_MODE_SOLDER && modes.solder.error)heater_off();
  }
  if(!pending){ADC2->CR2|=ADC_CR2_JEXTTRIG|ADC_CR2_JSWSTART;pending=1;}
}
static void adc_block(unsigned start) {
  unsigned k; uint32_t a = 0, b = 0, c = 0, sq = 0;
  float offset_counts = control.settings.i_offset * 4095.0f / control.settings.vdda;
  float current_scale = control.settings.vdda * control.settings.i_cal / (4095.0f * PSU_SHUNT_OHM * PSU_CURRENT_GAIN * PSU_CURRENT_ATTENUATION);
  for (k = start; k < start + PSU_ADC_MEAN_FRAMES * 3u; k += 3) {
    uint16_t v = adc_dma[k], i = adc_dma[k + 1], in = adc_dma[k + 2];
    if(modes.mode==PSU_MODE_CHARGE && control.enabled && modes.ovp_adc && control.ovp_raw>modes.ovp_adc)control.ovp_raw=modes.ovp_adc;
    if (Psu_FastSample(&control, v, i, in)) PsuApp_EmergencyOff();
    a += v; b += i; c += in; sq += (uint32_t)i * i;
  }
  Psu_CurrentMeanSquare(&control,
    ((float)sq / PSU_ADC_MEAN_FRAMES - 2.0f*offset_counts*((float)b / PSU_ADC_MEAN_FRAMES) + offset_counts*offset_counts) * current_scale*current_scale,
    PSU_ADC_BLOCK_SECONDS);
  adc_mean.vout = (uint16_t)(a / PSU_ADC_MEAN_FRAMES);
  adc_mean.current = (uint16_t)(b / PSU_ADC_MEAN_FRAMES);
  adc_mean.vin = (uint16_t)(c / PSU_ADC_MEAN_FRAMES);
  __DMB();
  ++adc_mean.sequence;
}
void HAL_ADC_ConvHalfCpltCallback(ADC_HandleTypeDef *adc) { if (adc->Instance == ADC1) adc_block(0); }
void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *adc) { if (adc->Instance == ADC1) adc_block(PSU_ADC_MEAN_FRAMES * 3u); }
void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *adc) { (void)adc; PsuApp_EmergencyOff(); control.fault |= PSU_F_ADC; control.enabled = 0; }
static int remote_idle_required(void) {
  return !control.enabled && discharge.state!=PSU_D_WAIT && discharge.state!=PSU_D_ACTIVE &&
    (!discharge.fired || HAL_GetTick()-discharge.last_pulse>=(uint32_t)control.settings.discharge_interval);
}
static void clamp_presets(void) {
  for(unsigned k=0;k<3;++k) {
    uint16_t mv=(uint16_t)(control.settings.vout_max*1000.0f+0.5f),ma=(uint16_t)(control.settings.i_max*1000.0f+0.5f);
    if(view.presets[k].millivolts>mv)view.presets[k].millivolts=mv;
    if(view.presets[k].milliamps>ma)view.presets[k].milliamps=ma;
  }
}
static void remote_execute(uint32_t off_requested) {
  if(remote_phase!=1)return;
  uint32_t key=lock();remote_error=0;
  if(remote.op!=REM_OFF && hUsbDeviceFS.dev_state!=USBD_STATE_CONFIGURED)remote_error="disconnected";
  else switch(remote.op) {
  case REM_GET:break;
  case REM_SET:
    if(control.soft_off || modes.mode==PSU_MODE_SOLDER || modes.mode==PSU_MODE_VOLTMETER || menu.page)remote_error="local_mode_required";
    else if(modes.mode==PSU_MODE_CHARGE && (remote.arg[0]!=PsuModes_FullMillivolts(&modes) || remote.arg[1]<100))remote_error="setpoint_range";
    else if(remote.arg[0]<1500 || remote.arg[0]>control.settings.vout_max*1000.0f+0.5f ||
       remote.arg[1]<50 || remote.arg[1]>control.settings.i_max*1000.0f+0.5f)remote_error="setpoint_range";
    else {request_v=(uint32_t)remote.arg[0];request_i=(uint32_t)remote.arg[1];if(modes.mode==PSU_MODE_CHARGE)PsuModes_SetCurrent(&modes,(uint16_t)request_i);else apply_setpoint(request_v/1000.0f,request_i/1000.0f);}
    break;
  case REM_ON:
    if(off_requested || cancel_remote_on)remote_error="cancelled";
    else if(menu.page || modes.mode==PSU_MODE_SOLDER || modes.mode==PSU_MODE_VOLTMETER)remote_error="local_mode_required";
    else if(PSU_LOW_SIDE_TEST)remote_error="test_mode";
    else {
      discharge_stop(PSU_D_IDLE);
      if(discharge.fired && HAL_GetTick()-discharge.last_pulse<(uint32_t)control.settings.discharge_interval){unlock(key);return;}
      if(!PsuModes_Start(&modes,&control,HAL_GetTick()))remote_error="blocked";
    }
    break;
  case REM_HEAT:
    if(off_requested || cancel_remote_on)remote_error="cancelled";
    else if(menu.page || modes.mode==PSU_MODE_CHARGE || modes.mode==PSU_MODE_VOLTMETER)remote_error="local_mode_required";
    else if(!PSU_SOLDER_TEMP_PROTECTION || remote.arg[0]<100 || remote.arg[0]>10000 ||
      remote.arg[1]<150 || remote.arg[1]>250 || control.settings.solder_voltage>18 ||
      control.settings.solder_current>3)remote_error="bench_range";
    else if(PsuModes_Busy(&modes,&control) || !remote_idle_required())remote_error="output_off_required";
    else if(control.fault || modes.solder.error)remote_error="blocked";
    else {
      remote_heat_target=modes.solder.target;
      PsuSolder_SetTarget(&modes,remote.arg[1]);
      int started=modes.mode==PSU_MODE_LAB?
        PsuModes_Select(&modes,&control,PSU_MODE_SOLDER,HAL_GetTick()):PsuModes_Start(&modes,&control,HAL_GetTick());
      if(!started){
        PsuSolder_SetTarget(&modes,remote_heat_target);remote_error="blocked";
      }else {remote_heat_until=HAL_GetTick()+(uint32_t)remote.arg[0];remote_heat_active=1;}
    }
    break;
  case REM_OFF: {
    request&=~8u;stop_output(0);
    break;
  }
  case REM_CLEAR:if(!Psu_ClearFault(&control))remote_error="clear_conditions";else timing_sources=timing_value=0;break;
  case REM_CONFIG:case REM_DEFAULTS:
    if(modes.mode==PSU_MODE_CHARGE || menu.page)remote_error="local_mode_required";
    else if(PsuModes_Busy(&modes,&control) || !remote_idle_required())remote_error="output_off_required";
    else if(remote.revision!=settings_revision)remote_error="revision_changed";
    else {
      gate_shutdown();
      if(!Psu_ApplySettings(&control,&remote.settings))remote_error="invalid_config";
      else {++settings_revision;clamp_presets();request_v=(uint32_t)(control.voltage_set*1000+0.5f);request_i=(uint32_t)(control.current_set*1000+0.5f);}
    }
    break;
  case REM_SAVE:
    if(PsuModes_Busy(&modes,&control) || !remote_idle_required())remote_error="output_off_required";
    else {save_pending=1;remote_phase=3;unlock(key);return;}
    break;
  case REM_PRESET:
    if(modes.mode!=PSU_MODE_LAB)remote_error="local_mode_required";
    else if(!remote_idle_required())remote_error="output_off_required";
    else if(remote.arg[0]<0 || remote.arg[0]>2 || remote.arg[1]<1500 || remote.arg[1]>control.settings.vout_max*1000.0f+0.5f ||
            remote.arg[2]<50 || remote.arg[2]>control.settings.i_max*1000.0f+0.5f)remote_error="setpoint_range";
    else view.presets[remote.arg[0]]=(PsuPreset){(uint16_t)remote.arg[1],(uint16_t)remote.arg[2]};
    break;
  default:remote_error="unknown_command";break;
  }
  __DMB();remote_phase=2;unlock(key);
}
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *tim) {
  uint32_t begin, key, sequence, command; uint16_t a, b, c; float t = -99.0f; uint8_t valid_temp = 0;
  if (tim->Instance != TIM3) return;
  begin = DWT->CYCCNT;
  key = lock(); sequence = adc_mean.sequence; a = adc_mean.vout; b = adc_mean.current; c = adc_mean.vin;
  command = request; request = 0; unlock(key);
  if (sequence != adc_consumed) {
    adc_consumed = sequence;
    Psu_Measurement(&control, a, b, c);
  }
  if (ADC2->SR & ADC_SR_EOC) {
    temp_adc = (uint16_t)ADC2->DR;
    if ((heartbeat % 10u) == 0) {
      if (PSU_NTC_CONFIGURED && temp_adc > 8 && temp_adc < 4087) {
        float r = control.settings.ntc_pull * (control.settings.ntc_to_gnd ? (float)temp_adc / (4095 - temp_adc) : (4095.0f - temp_adc) / temp_adc);
        t = 1.0f / (1.0f / 298.15f + logf(r / control.settings.ntc_r25) / control.settings.ntc_beta) - 273.15f;
        valid_temp = 1;
      }
      Psu_Temperature(&control, t, valid_temp);
      if(modes.mode==PSU_MODE_SOLDER && valid_temp && t>=control.settings.temp_trip){control.fault|=PSU_F_OTP;PsuApp_EmergencyOff();}
    }
  }
  if (command & 1u) {
    stop_output((command&16u)!=0);command&=~8u;
  }
  if (command & 2u) {
    if(modes.mode==PSU_MODE_CHARGE)PsuModes_SetCurrent(&modes,(uint16_t)request_i);
    else if(modes.mode==PSU_MODE_LAB)apply_setpoint(request_v / 1000.0f, request_i / 1000.0f);
  }
  if (command & 4u) {
    if(Psu_ClearFault(&control)){timing_sources=timing_value=0;}
  }
  if ((command & 8u) && !menu.page && !PSU_LOW_SIDE_TEST && remote_phase!=3) {
    key = lock(); discharge_stop(PSU_D_IDLE);
    /* Allow reverse inductor current to decay with both low sides ON before
       accepting ON, including an ON request arriving just after a shot. */
    if (discharge.fired && HAL_GetTick() - discharge.last_pulse < (uint32_t)control.settings.discharge_interval) request |= 8u;
    else {
      if(modes.mode==PSU_MODE_SOLDER && !PsuModes_Busy(&modes,&control)){
        heater_off();solder_relay(0);
      }
      (void)PsuModes_Start(&modes,&control,HAL_GetTick());
    }
    unlock(key);
  }
  /* Healthy OFF actively drives the low sides, so monitor it like RUN. */
  if (HAL_GetTick() - last_ui > 250u) {
    timing_record(PSU_TIMING_UI,HAL_GetTick()-last_ui);
    control.fault |= PSU_F_TIMING; Psu_Disable(&control);
  }
  Psu_Tick1kHz(&control);
  /* Independent thermal hysteresis and current hold, including output OFF.
     Count only consecutive fresh samples below 3 A at the 1 kHz control rate. */
  static uint8_t hot;
  static uint16_t hold;
  if (!control.temp_valid || control.temp_age_ms >= 200u || control.temp_c > 30.0f)
    hot=1;
  else if (control.temp_c < 25.0f) hot=0;
  if(control.current_raw>3.0f)hold=10u*PSU_CONTROL_HZ;
  else if(hold){
    if(control.current_raw<3.0f && control.adc_age_ms==1) --hold;
    else hold=10u*PSU_CONTROL_HZ;
  }
  HAL_GPIO_WritePin(FAN_GPIO_Port,FAN_Pin,(hot || hold)?GPIO_PIN_SET:GPIO_PIN_RESET);
  if (control.soft_off) {
    if (control.vout_raw <= 0.3f ||
        (control.reference_v <= 0.01f && (modes.mode==PSU_MODE_SOLDER || control.duty_buck <= 0.0f)) ||
        control.vin_raw > control.settings.vin_max - 1.0f ||
        HAL_GetTick() - soft_off_ms > 10000u)
      {
        /* Preserve a pending transfer, but do not declare the output safe
           merely because reference/duty reached zero. Poll the ADC below. */
        if(modes.lab_pending)PsuModes_Stop(&modes,&control);
        else stop_output(0);
      }
  }
  if (PSU_DISCHARGE_ENABLED && discharge.state == PSU_D_WAIT && control.ready_ms >= 100 && !control.fault && !control.config_errors) {
    discharge.last_pulse = discharge.window = HAL_GetTick(); discharge.window_v = control.vout_raw;
    discharge.state = PSU_D_ACTIVE;
  }
  remote_execute(command&1u);
  /* Match V5: read holder input at the end of the quiet sensing window,
     immediately before the thermal PID latches this frame's command.
     OFF may report the pin but cannot enter RUN or re-arm the heater. */
  uint32_t holder_pos=HAL_GetTick()-modes.solder.frame_ms;
  if(modes.mode==PSU_MODE_SOLDER &&
     ((!modes.solder_request && !heater_on) || (modes.solder.phase==PSU_SOL_RUN && !modes.solder.rail_recover && !modes.solder.cycle_ready &&
       holder_pos>=PSU_SOLDER_QUIET_MS && holder_pos<PSU_SOLDER_FRAME_MS)))
    modes.solder.stand=HAL_GPIO_ReadPin(solder_stand_GPIO_Port,solder_stand_Pin)==GPIO_PIN_RESET;
  PsuModes_Tick(&modes,&control,HAL_GetTick());
  if(modes.mode==PSU_MODE_LAB && control.enabled && menu.timer_minutes &&
     HAL_GetTick()-modes.started_ms>=60000u*menu.timer_minutes){
    PsuModes_Stop(&modes,&control);
    discharge_arm(HAL_GetTick());
  }
  if(remote_heat_active && ((int32_t)(HAL_GetTick()-remote_heat_until)>=0 || !modes.solder_request || hUsbDeviceFS.dev_state!=USBD_STATE_CONFIGURED)){
    if(modes.solder_request)PsuModes_Stop(&modes,&control);
    heater_off();
    PsuSolder_SetTarget(&modes,remote_heat_target);remote_heat_active=0;
  }
  solder_lab_poll();
  if (DWT->CYCCNT - begin > 36000u) {
    timing_record(PSU_TIMING_ISR,DWT->CYCCNT-begin);
    control.fault |= PSU_F_TIMING; Psu_Disable(&control);
  }
  actuator();solder_adc(HAL_GetTick()); ++heartbeat;
  if (DWT->CYCCNT - begin > max_cycles) max_cycles = DWT->CYCCNT - begin;
}
void HAL_GPIO_EXTI_Callback(uint16_t pin) { (void)pin; /* Debounce and actions run in foreground. */ }
void PsuApp_Snapshot(PsuView *v) {
  uint32_t key = lock(); v->control = control;
  v->modes=modes;v->menu=menu;v->meter_period_ms=meter_periods[meter_rate];
  v->discharge_state = discharge.state; v->discharge_pulses = discharge.pulses;
  v->discharge_ticks = discharge.ticks; v->settings_revision=settings_revision;
  v->hardware.arr=TIM1->ARR;v->hardware.psc=TIM1->PSC;
  v->hardware.ccr1=TIM1->CCR1;v->hardware.ccr2=TIM1->CCR2;v->hardware.ccr3=TIM1->CCR3;
  v->hardware.cr1=TIM1->CR1;v->hardware.ccmr1=TIM1->CCMR1;
  v->hardware.ccer=TIM1->CCER;v->hardware.bdtr=TIM1->BDTR;
  v->hardware.gpio_crh=GPIOA->CRH;v->hardware.afio_mapr=AFIO->MAPR;
  v->hardware.sd=(GPIOA->ODR&SD_Pin)?1u:0u;v->hardware.change=(GPIOC->ODR&GPIO_PIN_15)?1u:0u;
  v->hardware.heater=heater_on;
  v->hardware.pa6_mode=(GPIOB->CRH>>4)&15u;
  v->hardware.heater_ccr=TIM4->CCR4;
  v->hardware.heater_cr1=TIM4->CR1;v->hardware.heater_ccmr1=TIM4->CCMR2;v->hardware.heater_ccer=TIM4->CCER;
  uint32_t block=0;
  if(modes.mode!=PSU_MODE_SOLDER)block|=PSU_HB_MODE;
  if(!modes.solder_request)block|=PSU_HB_REQUEST;
  if(control.fault || control.config_errors || modes.solder.error)block|=PSU_HB_FAULT;
  if(!control.enabled || !modes.solder_on || modes.solder.phase!=PSU_SOL_RUN || modes.solder.rail_recover)block|=PSU_HB_RAIL;
  if(!modes.solder.valid)block|=PSU_HB_TIP;
  if(modes.solder.phase==PSU_SOL_RUN && modes.solder.position<PSU_SOLDER_QUIET_MS)block|=PSU_HB_QUIET;
  if(modes.solder.command<=0)block|=PSU_HB_PID_ZERO;
  if(!(TIM4->CR1&TIM_CR1_CEN) || !(TIM4->CCER&TIM_CCER_CC4E) ||
     !(RCC->APB1ENR&RCC_APB1ENR_TIM4EN) || (AFIO->MAPR&AFIO_MAPR_TIM4_REMAP) ||
     TIM4->PSC!=0 || TIM4->ARR!=PSU_HEATER_PWM_PERIOD || (v->hardware.pa6_mode!=11 && !(v->hardware.pa6_mode==2 && !heater_on)))block|=PSU_HB_TIMER;
  v->hardware.heater_block=block;

  v->hardware.heater_rises=heater_rises;
  v->hardware.vout_adc=adc_mean.vout;v->hardware.current_adc=adc_mean.current;
  v->hardware.vin_adc=adc_mean.vin;
  v->timing_sources=timing_sources;v->timing_value=timing_value;unlock(key);
  v->max_display_ms=max_display_ms;
  memcpy(v->presets, view.presets, sizeof(v->presets)); v->temp_adc = temp_adc;
  v->edit_current = edit_current; v->edit_digit = edit_current ? current_digit : voltage_digit; v->selected_preset = selected_preset;
  v->saved_notice = saved_notice; v->usb_drops = usb_drops; v->max_control_cycles = max_cycles;
}
static void post(uint32_t bits) { uint32_t key = lock(); request |= bits; unlock(key); }
static void set_values(uint32_t mv, uint32_t ma) {
  if(control.soft_off)return;
  uint32_t max_ma = (uint32_t)(control.settings.i_max * 1000.0f + 0.5f);
  if (mv < (uint32_t)(PSU_VOUT_MIN_V * 1000.0f)) mv = (uint32_t)(PSU_VOUT_MIN_V * 1000.0f);
  if (mv > (uint32_t)(control.settings.vout_max * 1000.0f)) mv = (uint32_t)(control.settings.vout_max * 1000.0f);
  if (ma < 50) ma = 50;
  if (ma > max_ma) ma = max_ma;
  if(modes.mode==PSU_MODE_CHARGE){mv=PsuModes_FullMillivolts(&modes);if(ma<100)ma=100;}
  uint32_t key = lock(); request_v = mv; request_i = ma; request |= 2u; unlock(key);
}
static void menu_page(uint8_t page){menu.page=page;menu.selected=menu.editing=menu.notice=0;encoder_reset();}
static __attribute__((noinline)) int select_mode_now(uint8_t mode){
  /* Both callers hold the actuator lock. */
  if(PsuModes_Busy(&modes,&control) || (PSU_LOW_SIDE_TEST && mode!=PSU_MODE_LAB)){menu.notice=1;return 0;}
  discharge_stop(PSU_D_IDLE);PsuApp_EmergencyOff();
  TIM1->CCMR1=(TIM1->CCMR1&~OC_MASK)|OC_LOW;TIM1->CCR1=TIM1->CCR2=0;TIM1->EGR=TIM_EGR_UG;
  int ok=PsuModes_Select(&modes,&control,mode,HAL_GetTick());
  if(ok){
    /* SOLDER selection already requests startup. Fault/config transitions
       may change routing, but must never arm a heater request. */
    if(mode==PSU_MODE_SOLDER && (control.fault || control.config_errors))PsuModes_Stop(&modes,&control);
    solder_relay(0); /* Apply new mode only after power PWM is OFF. */
    request&=~(2u|8u);cancel_remote_on=1;rx_tail=rx_head;rx_reset=1;++rx_epoch;
    request_v=mode==PSU_MODE_CHARGE?PsuModes_FullMillivolts(&modes):(uint32_t)(control.voltage_set*1000+0.5f);
    request_i=mode==PSU_MODE_CHARGE?modes.current_ma:(uint32_t)(control.current_set*1000+0.5f);
    if(mode==PSU_MODE_CHARGE)edit_current=1;
    menu_page(PSU_MENU_CLOSED);
  }
  return ok;
}
static __attribute__((noinline)) int select_mode(uint8_t mode){
  uint32_t key=lock();
  if(modes.mode==PSU_MODE_SOLDER && mode==PSU_MODE_LAB && !PSU_LOW_SIDE_TEST && remote_phase!=3){
    if(!modes.lab_pending){
      /* Stop heat before lowering the source. Never turn a disabled rail
         back on merely to perform this transition. */
      if(!control.soft_off)stop_output(0);
      modes.lab_pending=1;modes.lab_low_ms=0;
      modes.solder.route_ms=HAL_GetTick();modes.lab_request_fault=control.fault;
      /* SOLDER already rejects remote ON; Select flushes queued starts
         atomically when the transfer actually completes. */
      menu_page(PSU_MENU_CLOSED);
    }
    unlock(key);return 1;
  }
  int ok=select_mode_now(mode);unlock(key);return ok;
}
static __attribute__((noinline)) void solder_lab_poll(void){
  if(!modes.lab_pending)return;
  uint32_t key=lock(),now=HAL_GetTick();
  uint8_t expired=now-modes.solder.route_ms>=LAB_TRANSFER_TIMEOUT_MS;
  /* Heater demand was cleared before the transfer was armed. Busy blocks
     new starts/config changes; actuator independently enforces heater OFF. */
  if(expired || (control.fault&~modes.lab_request_fault) || control.config_errors || !control.initialized ||
     control.adc_age_ms>=3){
    modes.lab_pending=0;
    PsuModes_Stop(&modes,&control);
    if(expired)modes.solder.error=PSU_SOL_RAIL_TIMEOUT;
  }else if(!control.enabled && !(TIM1->BDTR&TIM_BDTR_MOE) &&
           (control.vout_raw<=LAB_TRANSFER_LOW_V ||
            (!control.fault && control.ready_ms>=100 && control.vout_raw<1.5f))){
    /* A healthy rail can retain ~1.3 V after PWM stops. Keep the stricter
       0.3 V check for a transfer requested with a pre-existing fault. */
    if(++modes.lab_low_ms>=LAB_TRANSFER_SETTLE_MS){
      /* Power and heater OFF before PC15 changes; the saved LAB V/A is
         restored by Select without automatically enabling the output. */
      modes.lab_pending=0;
      (void)select_mode_now(PSU_MODE_LAB);
    }
  }else modes.lab_low_ms=0;
  unlock(key);
}
static void menu_press(uint8_t long_press){
  if(long_press){menu_page(menu.page==PSU_MENU_ROOT?PSU_MENU_CLOSED:PSU_MENU_ROOT);return;}
  if(menu.editing){menu.editing=0;return;}
  if(menu.page==PSU_MENU_ROOT){
    if(menu.selected==0)menu_page(PSU_MENU_RAMP);
    else if(menu.selected==1)menu_page(PSU_MENU_CHARGE);
    else if(menu.selected==2)menu_page(PSU_MENU_SOLDER);
    else if(menu.selected==3)(void)select_mode(PSU_MODE_LAB);
    else if(menu.selected==4)menu_page(PSU_MENU_DISPLAY);
    else if(menu.selected==5)menu_page(PSU_MENU_CONFIG);
    else if(menu.selected==6)(void)select_mode(PSU_MODE_VOLTMETER);
    else if(menu.selected==7)menu_page(PSU_MENU_TIMER);
    else menu_page(PSU_MENU_CLOSED);
  } else if(menu.page==PSU_MENU_SOLDER){
    if(menu.selected==4){menu_page(PSU_MENU_ROOT);return;}
    if(PsuModes_Busy(&modes,&control)){menu.notice=1;return;}
    if(menu.selected==3){(void)select_mode(PSU_MODE_SOLDER);return;}
    menu.editing=1;
  } else if(menu.page==PSU_MENU_DISPLAY){
    if(menu.selected==3){menu_page(PSU_MENU_ROOT);return;}
    uint8_t *setting=menu.selected==0?&menu.display:menu.selected==1?&menu.solder_display:&menu.light_theme;
    *setting^=1u;
    save_pending=1;
  } else if(menu.page==PSU_MENU_TIMER){
    if(menu.selected==1){menu_page(PSU_MENU_ROOT);return;}
    if(PsuModes_Busy(&modes,&control)){menu.notice=1;return;}
    menu.editing=1;
  } else if(menu.page==PSU_MENU_CONFIG){
    if(menu.selected==2){menu_page(PSU_MENU_ROOT);return;}
    if(PsuModes_Busy(&modes,&control)){menu.notice=1;return;}
    menu.editing=1;
  } else if(menu.page==PSU_MENU_RAMP){
    if(menu.selected==3){menu_page(PSU_MENU_ROOT);return;}
    uint32_t key=lock();
    if(PsuModes_Busy(&modes,&control) || modes.mode==PSU_MODE_SOLDER){menu.notice=1;unlock(key);return;}
    static const float speed[3]={30.0f,10.0f,2.0f};
    control.settings.ramp_v_per_s=speed[menu.selected];++settings_revision;save_pending=1;menu_page(PSU_MENU_CLOSED);unlock(key);
  } else if(menu.page==PSU_MENU_CHARGE){
    if(menu.selected==6){menu_page(PSU_MENU_ROOT);return;}
    if(PsuModes_Busy(&modes,&control)){menu.notice=1;return;}
    if(menu.selected==5){(void)select_mode(PSU_MODE_CHARGE);return;}
    if(menu.selected==3){menu.notice=2;return;}
    menu.editing=1;
  }
}
static void menu_rotate(int32_t steps){
  menu.notice=0;
  if(!menu.editing){int count=menu.page==PSU_MENU_ROOT?9:menu.page==PSU_MENU_RAMP?4:menu.page==PSU_MENU_DISPLAY?4:menu.page==PSU_MENU_SOLDER?5:menu.page==PSU_MENU_CONFIG?3:menu.page==PSU_MENU_TIMER?2:7;int at=((int)menu.selected+steps)%count;if(at<0)at+=count;menu.selected=(uint8_t)at;return;}
  uint32_t key=lock();
  if(PsuModes_Busy(&modes,&control)){menu.editing=0;menu.notice=1;unlock(key);return;}
  int32_t value;
  if(menu.page==PSU_MENU_TIMER){
    value=(int32_t)menu.timer_minutes+steps;
    menu.timer_minutes=(uint8_t)(value<0?0:value>120?120:value);
    unlock(key);return;
  }
  if(menu.page==PSU_MENU_CONFIG){
    if(menu.selected==0){
      int32_t max=(int32_t)control.settings.vin_max;
      int32_t min=(int32_t)(control.settings.vin_min+0.999f);
      value=control.input_nominal_v?control.input_nominal_v+steps:steps>0?min+steps-1:0;
      control.input_nominal_v=(uint8_t)(value<min?0:value>max?max:value);
    }else{
      float amps=control.settings.input_current_max+steps*0.1f;
      control.settings.input_current_max=amps<0.1f?0.1f:amps>PSU_INPUT_CURRENT_MAX_A?PSU_INPUT_CURRENT_MAX_A:amps;
    }
    save_pending=1;++settings_revision;control.ready_ms=0;
    unlock(key);return;
  }
  if(menu.page==PSU_MENU_SOLDER){
    if(menu.selected==0){
      value=((int)modes.solder.tip+steps)%3;
      modes.solder.tip=(uint8_t)(value<0?value+3:value);
    }
    else if(menu.selected==1)PsuSolder_SetTarget(&modes,modes.solder.target+steps*5);
    else {value=modes.solder.sleep_target+steps*5;modes.solder.sleep_target=(uint16_t)(value<150?150:value>250?250:value);}
    unlock(key);return;
  }
  if(menu.selected==0)modes.chemistry=(uint8_t)((modes.chemistry+(steps&1))&1);
  else if(menu.selected==1){value=modes.cells+steps;modes.cells=(uint8_t)(value<1?1:value>6?6:value);}
  else if(menu.selected==2){value=modes.current_ma+steps*50;int32_t max=(int32_t)(control.settings.i_max*1000);modes.current_ma=(uint16_t)(value<100?100:value>max?max:value);}
  else if(menu.selected==4){value=modes.hours+steps;modes.hours=(uint8_t)(value<1?1:value>12?12:value);}
  if(modes.mode==PSU_MODE_CHARGE){(void)PsuModes_Select(&modes,&control,PSU_MODE_CHARGE,HAL_GetTick());request_v=PsuModes_FullMillivolts(&modes);request_i=modes.current_ma;}
  unlock(key);
}
static void button(unsigned button, uint8_t long_press) {
  /* Inputs can run inside an LCD transfer. Only snapshot the two flags used
     here, instead of stacking a complete telemetry/display view. */
  uint32_t snapshot_key=lock();
  uint8_t enabled=control.enabled,busy=(uint8_t)PsuModes_Busy(&modes,&control);
  unlock(snapshot_key);
  if (button == 0) {
    if(!menu.page && modes.mode==PSU_MODE_VOLTMETER){
      if(!long_press && !select_mode(PSU_MODE_LAB))menu.notice=1;
      return;
    }
    if(!long_press && !menu.page && modes.mode==PSU_MODE_CHARGE && modes.phase==PSU_CH_FULL){
      (void)select_mode(PSU_MODE_LAB);return;
    }
    if(long_press || menu.page){menu_press(long_press);return;}
    if(modes.mode==PSU_MODE_SOLDER)return;
    uint8_t *digit = edit_current ? &current_digit : &voltage_digit;
    *digit = (uint8_t)((*digit + 1u) % (edit_current ? 3u : 4u));
    encoder_reset();
  }
  else if (button == 1) { /* BT1 PB13: short ON/OFF, hold mode toggle. */
    if(modes.mode==PSU_MODE_VOLTMETER)return;
    if(long_press){
      uint32_t key=lock();
      /* Do not clear the active SOLDER ramp before queuing LAB transfer. */
      if(modes.mode!=PSU_MODE_SOLDER || remote_phase==3 || PSU_LOW_SIDE_TEST)
        PsuModes_Stop(&modes,&control);
      if(remote_phase==3 || PSU_LOW_SIDE_TEST){
        PsuApp_EmergencyOff();menu_page(PSU_MENU_ROOT);menu.notice=1;
      }else{
        uint8_t target=modes.mode==PSU_MODE_SOLDER?PSU_MODE_LAB:PSU_MODE_SOLDER;
        if(select_mode(target)){
          /* SOLDER starts through ROUTE/PRECHARGE automatically. LAB stays
             OFF; the long press must not queue a second short-press action. */
          request&=~(2u|8u);remote_heat_active=0;
        }
      }
      unlock(key);
    }else post(menu.page || busy ? 1u : 8u);
  } else if(menu.page){if(button==2){if(menu.editing)menu.editing=0;else menu_page(menu.page==PSU_MENU_ROOT?PSU_MENU_CLOSED:PSU_MENU_ROOT);}return;}
  else if (button == 2) { if(modes.mode==PSU_MODE_CHARGE)edit_current=1;else edit_current ^= 1u; encoder_reset(); }
  else {
    if(modes.mode==PSU_MODE_VOLTMETER){
      if(!long_press){menu.notice=0;meter_rate=(uint8_t)(button-3);last_meter=HAL_GetTick()-meter_periods[meter_rate];}
      return;
    }
    if(modes.mode==PSU_MODE_SOLDER){uint32_t key=lock();PsuSolder_SetTarget(&modes,250+(int32_t)(button-3)*50);unlock(key);return;}
    if(enabled || modes.mode!=PSU_MODE_LAB)return;
    unsigned slot = button - 3; selected_preset = (uint8_t)slot;
    if (long_press && !enabled) {
      view.presets[slot].millivolts = (uint16_t)request_v; view.presets[slot].milliamps = (uint16_t)request_i; save_pending = 1;
    } else if (!long_press && !enabled) set_values(view.presets[slot].millivolts, view.presets[slot].milliamps);
  }
}
static void inputs(uint32_t now) {
  static uint8_t raw[6], stable[6], fired[6];
  static uint32_t changed[6], pressed[6];
  static const uint16_t pins[6] = {GPIO_PIN_4, GPIO_PIN_13, GPIO_PIN_8, GPIO_PIN_7, GPIO_PIN_6, GPIO_PIN_5};
  static const int32_t increments[4] = {10, 100, 1000, 10000};
  int16_t delta; unsigned k;
  for (k = 0; k < 6; ++k) {
    uint8_t down = HAL_GPIO_ReadPin(GPIOB, pins[k]) == GPIO_PIN_RESET;
    if (down != raw[k]) { raw[k] = down; changed[k] = now; }
    if (now - changed[k] >= 25u && stable[k] != down) {
      stable[k] = down;
      if (down) { pressed[k] = now; fired[k] = 0;
        /* Output OFF is immediate after debounce; ON requires release. */
        if (k == 1 && PsuModes_Busy(&modes,&control)) { post(1u); fired[k] = 2; }
      } else if (!fired[k]) button(k, 0);
    }
    if (stable[k] && fired[k]!=1 && now - pressed[k] >= 700u) { button(k, 1); fired[k] = 1; }
  }
  delta = encoder_delta(now);
  encoder_remainder += delta;
  if (encoder_remainder >= PSU_ENCODER_COUNTS || encoder_remainder <= -PSU_ENCODER_COUNTS) {
    int32_t steps = PSU_ENCODER_DIRECTION * (encoder_remainder / PSU_ENCODER_COUNTS); int32_t value;
    encoder_remainder %= PSU_ENCODER_COUNTS;
    if(menu.page){menu_rotate(steps);return;}
    if(modes.mode==PSU_MODE_DUTY){
      uint32_t key=lock();
      if(control.enabled){int32_t duty=control.manual_duty_pm+steps*5;control.manual_duty_pm=(uint16_t)(duty<0?0:duty>900?900:duty);}
      unlock(key);return;
    }
    if(modes.mode==PSU_MODE_SOLDER){uint32_t key=lock();PsuSolder_SetTarget(&modes,modes.solder.target+steps*5);unlock(key);return;}
    if(modes.mode==PSU_MODE_CHARGE)edit_current=1;
    value = (int32_t)(edit_current ? request_i : request_v) + steps * increments[edit_current ? current_digit : voltage_digit];
    if (edit_current) { int32_t max_ma = (int32_t)(control.settings.i_max * 1000.0f + 0.5f); if (value < 50) value = 50; if (value > max_ma) value = max_ma; set_values(request_v, (uint32_t)value); }
    else { if (value < 1500) value = 1500; if (value > (int32_t)(control.settings.vout_max*1000)) value = (int32_t)(control.settings.vout_max*1000); set_values((uint32_t)value, request_i); }
  }
}
void PsuApp_UsbRx(const uint8_t *data, uint32_t length) {
  while(length--) {
    uint8_t c=*data++;
    if(c=='!') {
        uint32_t key=lock();cancel_remote_on=1;modes.lab_pending=0;modes.lab_low_ms=0;PsuApp_EmergencyOff();
      /* Cancel both queued bytes and a partially parsed ON line. Otherwise
         the newline after '!' could complete and later execute that ON. */
      rx_tail=rx_head;rx_overflow=0;rx_reset=1;
      ++rx_epoch;
      request=(request&~8u)|1u|16u;unlock(key);continue;
    }
    if(c=='?'){query_log=1;continue;}
    uint32_t next=(rx_head+1u)&2047u;
    if(next==rx_tail){rx_overflow=1;++rx_drops;continue;}
    rx_ring[rx_head]=c;__DMB();rx_head=next;
  }
}
static void usb_receive_line(void) {
  if(remote_phase)return;
  /* A continuous malformed USB stream must yield back to buttons/display. */
  unsigned budget=128;
  while(budget--) {
    /* '!' may flush the ring from the USB ISR. Dequeue and generation checks
       keep that flush atomic with this foreground parser. */
    uint32_t key=lock();
    if(rx_reset){rx_length=rx_discard=0;rx_reset=0;}
    if(rx_overflow){rx_tail=rx_head;rx_overflow=0;rx_length=0;rx_discard=1;}
    if(rx_tail==rx_head){unlock(key);return;}
    uint32_t epoch=rx_epoch;
    uint8_t c=rx_ring[rx_tail];rx_tail=(rx_tail+1u)&2047u;unlock(key);
    if(c=='\r')continue;
    if(c=='\n') {
      if(rx_discard){rx_discard=0;rx_length=0;continue;}
      if(!rx_length)continue;
      rx_line[rx_length]=0;rx_length=0;
      PsuSettings base;key=lock();base=control.settings;unlock(key);
      remote_error=PsuRemote_Parse(rx_line,&base,&remote);
      key=lock();
      if(epoch!=rx_epoch){rx_length=rx_discard=0;unlock(key);return;}
      cancel_remote_on=0;__DMB();remote_phase=remote_error?2:1;unlock(key);return;
    }
    if(c<32 || c>126 || rx_length>=sizeof(rx_line)-1){rx_discard=1;rx_length=0;continue;}
    if(!rx_discard)rx_line[rx_length++]=(char)c;
  }
}
static uint32_t usb_reply(const PsuView *s) {
  static const char *ops[]={"GET","SET","ON","OFF","CLEAR","CFG","DEFAULTS","SAVE","PRESET","HEAT"};
  const char *error=remote_error?remote_error:"ok";
  int n=snprintf((char *)tx_buffer,sizeof(tx_buffer),
    "{\"type\":\"reply\",\"protocol\":1,\"fw\":\"BBV6.89-PWM30K\",\"id\":%lu,\"op\":\"%s\",\"ok\":%s,\"error\":\"%s\",\"rev\":%lu,\"enabled\":%u,\"fault\":%lu,\"start_block\":%lu,\"set_mV\":%ld,\"set_mA\":%ld,\"softstart\":true,\"settings\":",
    (unsigned long)remote.id,remote.op<10?ops[remote.op]:"?",remote_error?"false":"true",error,
    (unsigned long)s->settings_revision,s->control.enabled,(unsigned long)s->control.fault,(unsigned long)s->control.start_block,
    (long)(s->control.voltage_set*1000+0.5f),(long)(s->control.current_set*1000+0.5f));
  if(n<0 || (unsigned)n>=sizeof(tx_buffer))return 0;
  size_t used=(size_t)n,added=PsuSettings_Json(&s->control.settings,(char *)tx_buffer+used,sizeof(tx_buffer)-used);
  if(!added)return 0;
  used+=added;
  n=snprintf((char *)tx_buffer+used,sizeof(tx_buffer)-used,
    ",\"presets\":[[%u,%u],[%u,%u],[%u,%u]],\"caps\":{\"vout_mV\":%lu,\"i_mA\":%lu,\"ipeak_mA\":%lu,\"vin_mV\":%lu,\"power_mW\":%lu,\"input_mA\":%lu,\"ovp_mV\":%lu},\"mode\":%u,\"time_s\":%lu,\"change\":%lu}\r\n",
    s->presets[0].millivolts,s->presets[0].milliamps,s->presets[1].millivolts,s->presets[1].milliamps,s->presets[2].millivolts,s->presets[2].milliamps,
    (unsigned long)(PSU_VOUT_MAX_V*1000+0.5f),(unsigned long)(PSU_CURRENT_MAX_A*1000+0.5f),(unsigned long)(PSU_CURRENT_PEAK_A*1000+0.5f),
    (unsigned long)(PSU_VIN_MAX_V*1000+0.5f),(unsigned long)(PSU_POWER_MAX_W*1000+0.5f),(unsigned long)(PSU_INPUT_CURRENT_MAX_A*1000+0.5f),(unsigned long)(PSU_OUTPUT_OVP_ABS_V*1000+0.5f),
    s->modes.mode,(unsigned long)s->modes.run_seconds,(unsigned long)s->hardware.change);
  if(n<0 || (size_t)n>=sizeof(tx_buffer)-used)return 0;
  return (uint32_t)(used+(size_t)n);
}
static void usb_poll(uint32_t now) {
  PsuView s; uint32_t key; int configured, busy;
  key = lock();
  configured = hUsbDeviceFS.dev_state == USBD_STATE_CONFIGURED && hUsbDeviceFS.pClassData != 0;
  busy = configured ? ((USBD_CDC_HandleTypeDef *)hUsbDeviceFS.pClassData)->TxState != 0 : 0;
  unlock(key);
  if (!configured) {
    tx_length=0;key=lock();rx_tail=rx_head;rx_length=rx_discard=0;
    if(remote_phase!=3)remote_phase=0;
    unlock(key);return;
  }
  usb_receive_line();
  if(query_log){query_log=0;last_log=now-100u;}
  /* Buffer stays immutable until the USB class has finished its transfer. */
  if (busy) { if (now - last_log >= 100u) { ++usb_drops; last_log = now; } return; }
  if(remote_phase==2) {
    PsuApp_Snapshot(&s);tx_length=usb_reply(&s);
    if(tx_length){key=lock();if(CDC_Transmit_FS(tx_buffer,(uint16_t)tx_length)==USBD_OK)remote_phase=0;else ++usb_drops;unlock(key);}
    return;
  }
  if (now - last_log < 100u) {
    uint16_t period=meter_periods[meter_rate];
    if(modes.mode==PSU_MODE_VOLTMETER && now-last_meter>=period){
      uint32_t mv;unsigned valid;
      key=lock();
      mv=(uint32_t)(control.vout_raw*1000.0f+0.5f);
      valid=control.initialized && control.adc_age_ms<3 && control.vout_raw<=control.settings.vout_max;
      unlock(key);
      int size=snprintf((char *)tx_buffer,sizeof(tx_buffer),
        "{\"type\":\"meter\",\"ms\":%lu,\"mV\":%lu,\"period_ms\":%u,\"valid\":%u}\r\n",
        (unsigned long)now,(unsigned long)mv,period,valid);
      if(size>0 && (unsigned)size<sizeof(tx_buffer)){
        key=lock();
        if(CDC_Transmit_FS(tx_buffer,(uint16_t)size)==USBD_OK)last_meter=now;
        unlock(key);
      }
    }
    return;
  }
  last_log = now; PsuApp_Snapshot(&s);
  tx_length = (uint32_t)snprintf((char *)tx_buffer, sizeof(tx_buffer),
    "{\"type\":\"telemetry\",\"protocol\":1,\"enabled\":%u,\"rev\":%lu,\"softstart\":true,\"rx_drops\":%lu,\"ms\":%lu,\"vin_mV\":%ld,\"vout_mV\":%ld,\"iout_mA\":%ld,\"temp_dC\":%ld,\"temp_adc\":%u,\"set_mV\":%ld,\"set_mA\":%ld,\"state\":%u,\"fault\":%lu,\"config\":%lu,\"buck_pm\":%ld,\"boost_ho_pm\":%ld,\"cycles\":%lu,\"drops\":%lu,\"vin_warn\":%u,\"temp_valid\":%u,\"irms_mA\":%ld,\"samples\":%lu,\"bench\":%u,\"imax_mA\":%u,\"ipeak_mA\":%u,\"pmax_W\":%u,\"start_block\":%lu,\"ready_ms\":%u,\"adc_age\":%lu,\"dma_left\":%u,\"adc_src\":\"cont\",\"ilim_mA\":%ld,\"ratio_pm\":%ld,\"cv_pm\":%ld,\"cc_pm\":%ld,\"ref_mV\":%ld,\"drain\":{\"state\":%u,\"pulses\":%lu,\"ticks\":%u},\"trip\":{\"cause\":%lu,\"sample\":%lu,\"vo_adc\":%u,\"io_adc\":%u,\"vi_adc\":%u,\"ovp_adc\":%u}",
    s.control.enabled,(unsigned long)s.settings_revision,(unsigned long)rx_drops,
    (unsigned long)now, (long)(s.control.vin*1000), (long)(s.control.vout*1000), (long)(s.control.current*1000), (long)(s.control.temp_c*10), s.temp_adc,
    (long)(s.control.voltage_set*1000), (long)(s.control.current_set*1000), s.control.state, (unsigned long)s.control.fault, (unsigned long)s.control.config_errors,
    (long)(s.control.duty_buck*1000), (long)(s.control.duty_boost_ho*1000), (unsigned long)s.max_control_cycles, (unsigned long)s.usb_drops,
    s.control.vin_warning, s.control.temp_valid, (long)(sqrtf(s.control.continuous_i2)*1000), (unsigned long)s.control.samples,
    (unsigned)PSU_BENCH_MODE, (unsigned)(s.control.settings.i_max*1000), (unsigned)(s.control.settings.i_peak*1000), (unsigned)s.control.settings.power_max, (unsigned long)s.control.start_block,s.control.ready_ms,
    (unsigned long)s.control.adc_age_ms, (unsigned)DMA1_Channel1->CNDTR,
    (long)(s.control.current_limit*1000), (long)(s.control.ratio*1000),
    (long)(s.control.cv_command*1000), (long)(s.control.cc_command*1000), (long)(s.control.reference_v*1000),
    (unsigned)s.discharge_state, (unsigned long)s.discharge_pulses, (unsigned)s.discharge_ticks,
    (unsigned long)s.control.fault_sample.cause, (unsigned long)s.control.fault_sample.sample_index,
    (unsigned)s.control.fault_sample.vout_adc, (unsigned)s.control.fault_sample.current_adc,
    (unsigned)s.control.fault_sample.vin_adc, (unsigned)s.control.fault_sample.ovp_adc);
  if(tx_length>=sizeof(tx_buffer))return;
  int tail=snprintf((char *)tx_buffer+tx_length,sizeof(tx_buffer)-tx_length,
    ",\"ui_draw_ms\":%lu,\"timing_src\":%lu,\"timing_value\":%lu,\"precharge_hold\":%u,\"ramp_active\":%u,\"ramp_mV_s\":%lu,\"cv_sat\":%u,\"vout_div_pm\":%lu,\"adc\":{\"vo\":%u,\"io\":%u,\"vi\":%u},\"pwm\":{\"arr\":%lu,\"psc\":%lu,\"ccr1\":%lu,\"ccr2\":%lu,\"cr1\":%lu,\"ccmr1\":%lu,\"ccer\":%lu,\"bdtr\":%lu,\"gpio_crh\":%lu,\"afio_mapr\":%lu,\"sd\":%lu},\"mode\":%u,\"time_s\":%lu,\"change\":%lu,\"charge\":{\"chem\":%u,\"cells\":%u,\"phase\":%u,\"reason\":%u,\"set_mA\":%u,\"end_mA\":%u,\"limit_h\":%u,\"tail_ms\":%lu,\"mAh10\":%lu,\"start_mV\":%u,\"end_mV\":%u,\"seconds\":%lu},\"solder\":{\"tip\":%u,\"phase\":%u,\"reason\":%u,\"temp_dC\":%ld,\"target_C\":%u,\"active_C\":%u,\"sleep_C\":%u,\"stand\":%u,\"valid\":%u,\"adc\":%u,\"trip_adc\":%u,\"duty_pm\":%ld,\"ccr1\":%lu,\"heater\":%lu,\"protect\":%u,\"active_low\":0,\"pwm_hz\":10000,\"pin\":\"PB9\",\"timer\":\"TIM4_CH4\",\"block\":%lu,\"cr1\":%lu,\"ccmr1\":%lu,\"ccer\":%lu,\"cycle_ms\":50,\"quiet_ms\":15,\"on_ms\":%u,\"cycle_pos_ms\":%u,\"sample_age_ms\":%lu,\"pin_mode\":%lu,\"rises\":%lu,\"health_now\":%lu,\"health_seen\":%lu,\"stop_flags\":%lu,\"stop_fault\":%lu,\"stop_block\":%lu,\"stop_ms\":%lu,\"pid_demand_pm\":%ld,\"heat_cmd_pm\":%ld,\"pid_dterm_pm\":%ld,\"slew_limited\":%u,\"load_limit_pm\":%u,\"rail_recover\":%u,\"rail_events\":%lu,\"zero_cause\":%u}}\r\n",
    (unsigned long)s.max_display_ms,
    (unsigned long)s.timing_sources,(unsigned long)s.timing_value,
    (unsigned)s.control.precharge_hold,
    (unsigned)(s.control.enabled && s.control.reference_v<s.control.voltage_set),
    (unsigned long)(s.control.settings.ramp_v_per_s*1000.0f+0.5f),
    (unsigned)(s.control.enabled && s.control.ratio>=11.24f), (unsigned long)(PSU_VOUT_DIVIDER*1000.0f),
    s.hardware.vout_adc,s.hardware.current_adc,s.hardware.vin_adc,
    (unsigned long)s.hardware.arr,(unsigned long)s.hardware.psc,
    (unsigned long)s.hardware.ccr1,(unsigned long)s.hardware.ccr2,
    (unsigned long)s.hardware.cr1,(unsigned long)s.hardware.ccmr1,
    (unsigned long)s.hardware.ccer,(unsigned long)s.hardware.bdtr,
    (unsigned long)s.hardware.gpio_crh,(unsigned long)s.hardware.afio_mapr,(unsigned long)s.hardware.sd,s.modes.mode,(unsigned long)s.modes.run_seconds,(unsigned long)s.hardware.change,
    s.modes.chemistry,s.modes.cells,s.modes.phase,s.modes.error,s.modes.current_ma,PsuModes_EndMilliamps(&s.modes),s.modes.hours,(unsigned long)s.modes.tail_ms,(unsigned long)s.modes.mah_d10,
    s.modes.charge_start_mv,s.modes.charge_end_mv,(unsigned long)s.modes.charge_seconds,
    s.modes.solder.tip,s.modes.solder.phase,s.modes.solder.error,(long)(s.modes.solder.temperature*10),
    s.modes.solder.target,s.modes.solder.active_target,s.modes.solder.sleep_target,s.modes.solder.sleeping,s.modes.solder.valid,s.modes.solder.raw,s.modes.solder.trip_adc,
    (long)(s.modes.solder.duty*1000),(unsigned long)s.hardware.heater_ccr,(unsigned long)s.hardware.heater,(unsigned)PSU_SOLDER_TEMP_PROTECTION,(unsigned long)s.hardware.heater_block,(unsigned long)s.hardware.heater_cr1,(unsigned long)s.hardware.heater_ccmr1,(unsigned long)s.hardware.heater_ccer,s.modes.solder.on_ms,s.modes.solder.position,
    (unsigned long)(HAL_GetTick()-s.modes.solder.last_sample_ms),
    (unsigned long)s.hardware.pa6_mode,(unsigned long)s.hardware.heater_rises,
    (unsigned long)s.modes.solder.health_now,(unsigned long)s.modes.solder.health_seen,
    (unsigned long)s.modes.solder.stop_flags,(unsigned long)s.modes.solder.stop_fault,
    (unsigned long)s.modes.solder.stop_block,(unsigned long)s.modes.solder.stop_ms,
    (long)(s.modes.solder.pid_demand*1000),(long)((s.modes.solder.stop_ms?s.modes.solder.stop_heat_cmd:s.modes.solder.slew_duty)*1000),
    (long)(s.modes.solder.d_term*1000),(unsigned)s.modes.solder.slew_limited,
    (unsigned)s.modes.solder.load_limit_pm,(unsigned)s.modes.solder.rail_recover,
    (unsigned long)s.modes.solder.rail_events,(unsigned)s.modes.solder.zero_cause);

  if(tail<0 || (uint32_t)tail>=sizeof(tx_buffer)-tx_length)return;
  tx_length+=(uint32_t)tail;
  if (tx_length < sizeof(tx_buffer)) {
    key = lock(); if (CDC_Transmit_FS(tx_buffer, (uint16_t)tx_length) != USBD_OK) ++usb_drops; unlock(key);
  }
}
/* Standalone pin waveform: no ADC/PID/USB or output-start commands run.
   Called only by the boot-time diagnostic branch, never by the normal app. */
void PsuApp_PinTestInit(void) {
  GPIO_InitTypeDef gpio={0};
  __HAL_RCC_GPIOA_CLK_ENABLE();__HAL_RCC_GPIOB_CLK_ENABLE();__HAL_RCC_GPIOC_CLK_ENABLE();
  __HAL_RCC_TIM4_CLK_ENABLE();
  PsuApp_EmergencyOff();
  TIM1->CR1&=~TIM_CR1_CEN;TIM1->CCER=0;
  gpio.Mode=GPIO_MODE_OUTPUT_PP;gpio.Speed=GPIO_SPEED_FREQ_LOW;
  gpio.Pin=SD_Pin;HAL_GPIO_WritePin(SD_GPIO_Port,SD_Pin,GPIO_PIN_RESET);HAL_GPIO_Init(SD_GPIO_Port,&gpio);
  gpio.Pin=GPIO_PIN_15;solder_relay(0);HAL_GPIO_Init(GPIOC,&gpio);

  MODIFY_REG(AFIO->MAPR,AFIO_MAPR_TIM3_REMAP|AFIO_MAPR_SWJ_CFG,AFIO_MAPR_SWJ_CFG_JTAGDISABLE);
  __HAL_RCC_TIM4_CLK_ENABLE();MODIFY_REG(AFIO->MAPR,AFIO_MAPR_TIM3_REMAP|AFIO_MAPR_SWJ_CFG,AFIO_MAPR_SWJ_CFG_JTAGDISABLE);
  gpio.Pin=HEATER_Pin;gpio.Mode=GPIO_MODE_AF_PP;gpio.Speed=GPIO_SPEED_FREQ_HIGH;
  HAL_GPIO_WritePin(HEATER_GPIO_Port,HEATER_Pin,GPIO_PIN_RESET);
  TIM4->CR1=0;TIM4->DIER=0;TIM4->PSC=0;TIM4->ARR=7199;TIM4->CCR4=3600;
  TIM4->CCMR2=TIM_CCMR2_OC4PE|(TIM_OCMODE_PWM1<<8);TIM4->CCER=TIM_CCER_CC4E;
  TIM4->EGR=TIM_EGR_UG;TIM4->CR1=TIM_CR1_ARPE|TIM_CR1_CEN;
  HAL_GPIO_Init(HEATER_GPIO_Port,&gpio);
}
void PsuApp_Init(void) {
  GPIO_InitTypeDef gpio = {0};
  PsuApp_EmergencyOff(); Psu_Init(&control);
  PsuModes_Init(&modes);
  HAL_GPIO_WritePin(GPIOC, GPIO_PIN_15|GPIO_PIN_14, GPIO_PIN_RESET);
  HAL_GPIO_WritePin(GPIOC, GPIO_PIN_13, PSU_LED_ACTIVE_LOW ? GPIO_PIN_SET : GPIO_PIN_RESET);
  HAL_GPIO_WritePin(GPIOB, CS_Pin, GPIO_PIN_SET);
  gpio.Pin=GPIO_PIN_11;gpio.Mode=GPIO_MODE_INPUT;gpio.Pull=GPIO_PULLUP;HAL_GPIO_Init(GPIOB,&gpio);
  gpio.Pin = GPIO_PIN_4|GPIO_PIN_5|GPIO_PIN_6|GPIO_PIN_7|GPIO_PIN_8|GPIO_PIN_13;
  gpio.Mode = GPIO_MODE_IT_RISING_FALLING; gpio.Pull = GPIO_PULLUP; HAL_GPIO_Init(GPIOB, &gpio);
  HAL_NVIC_DisableIRQ(EXTI15_10_IRQn);HAL_NVIC_DisableIRQ(TIM2_IRQn);
  HAL_NVIC_SetPriority(EXTI15_10_IRQn,5,0);HAL_NVIC_EnableIRQ(EXTI15_10_IRQn);
  __HAL_RCC_TIM4_CLK_ENABLE();MODIFY_REG(AFIO->MAPR,AFIO_MAPR_TIM3_REMAP|AFIO_MAPR_SWJ_CFG,AFIO_MAPR_SWJ_CFG_JTAGDISABLE);
  HAL_GPIO_WritePin(HEATER_GPIO_Port,HEATER_Pin,GPIO_PIN_RESET);
  gpio.Pin=HEATER_Pin;gpio.Mode=GPIO_MODE_OUTPUT_PP;gpio.Speed=GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(HEATER_GPIO_Port,&gpio);
  TIM4->CR1=0;TIM4->PSC=0;TIM4->ARR=PSU_HEATER_PWM_PERIOD;TIM4->CCR4=0;
  TIM4->CCMR2=TIM_CCMR2_OC4PE|(TIM_OCMODE_FORCED_INACTIVE<<8);
  TIM4->CCER=TIM_CCER_CC4E;TIM4->EGR=TIM_EGR_UG;
  TIM4->CR1=TIM_CR1_ARPE|TIM_CR1_CEN;
  view.presets[0] = (PsuPreset){5000,1000}; view.presets[1] = (PsuPreset){12000,3000}; view.presets[2] = (PsuPreset){24000,2000};
  {PsuSettings loaded;uint16_t displays=0;
    if(PsuStorage_LoadUI(view.presets,&loaded,&displays)) (void)Psu_ApplySettings(&control,&loaded);
    menu.display=displays&1u;menu.solder_display=(displays>>1)&1u;control.input_nominal_v=(displays>>2)&63u;menu.light_theme=(displays>>8)&1u;
  }
  /* Keep old CRC-valid presets, but clamp legacy 8..15 A values in RAM.
     Loading never enables output or silently rewrites Flash. */
  clamp_presets();
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk; DWT->CYCCNT = 0; DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
  /* LCD reset delays finish before starting ADC DMA and its timing monitor. */
  PsuDisplay_Init(); last_ui = HAL_GetTick();
  if (HAL_ADCEx_Calibration_Start(&hadc1) != HAL_OK || HAL_ADCEx_Calibration_Start(&hadc2) != HAL_OK) Error_Handler();
  if (HAL_TIM_Encoder_Start(&htim2, TIM_CHANNEL_ALL) != HAL_OK) Error_Handler();
  encoder_reset();
  if (HAL_ADC_Start(&hadc2) != HAL_OK || HAL_ADC_Start_DMA(&hadc1, (uint32_t *)adc_dma, sizeof(adc_dma)/sizeof(adc_dma[0])) != HAL_OK) Error_Handler();
  /* Do not HAL_TIM_PWM_Start: that enables MOE before interlocks are checked.
     Latch zero into the preloaded compares before MOE can ever be set. */
  TIM1->CCR1 = TIM1->CCR2 = 0;
  TIM1->EGR = TIM_EGR_UG;
  TIM1->CCER &= ~(TIM_CCER_CC1NE | TIM_CCER_CC2NE | TIM_CCER_CC3E | TIM_CCER_CC3NE);
  TIM1->CCER |= TIM_CCER_CC1E | TIM_CCER_CC2E;
  TIM1->CR1 |= TIM_CR1_CEN;
  HAL_NVIC_SetPriority(TIM3_IRQn,1,0);HAL_NVIC_EnableIRQ(TIM3_IRQn);
  if (HAL_TIM_Base_Start_IT(&htim3) != HAL_OK) Error_Handler();
  /* Independent watchdog ~0.8 s at typical 40kHz LSI; main must see TIM4 alive. */
  IWDG->KR = 0xCCCCu; IWDG->KR = 0x5555u; IWDG->PR = 4; IWDG->RLR = 499;
  while (IWDG->SR != 0) { /* Clocked register update; watchdog also bounds a fault here. */ }
  IWDG->KR = 0xAAAAu;
}
static uint32_t target_beep_seen,target_beep_until;
static uint8_t target_beep_active;
static void buzzer_update(uint32_t now){
  uint32_t key=lock();
  uint8_t fault=control.fault || (modes.mode==PSU_MODE_SOLDER && modes.solder.error);
  uint8_t allowed=modes.mode==PSU_MODE_SOLDER && control.enabled && modes.solder.valid && modes.solder_request &&
    modes.solder.phase==PSU_SOL_RUN && !modes.solder.sleeping && !fault;
  if(target_beep_seen!=modes.solder.target_event){
    target_beep_seen=modes.solder.target_event;
    target_beep_active=allowed;target_beep_until=now+PSU_SOLDER_TARGET_BEEP_MS;
  }
  if(!allowed || (int32_t)(now-target_beep_until)>=0)target_beep_active=0;
  static uint8_t full_seen;
  static uint32_t charge_beep_start;
  uint8_t full=modes.mode==PSU_MODE_CHARGE && modes.phase==PSU_CH_FULL;
  if(full && !full_seen)charge_beep_start=now;
  full_seen=full;
  uint8_t alarm=(control.fault & ~PSU_F_OCP) || (modes.mode==PSU_MODE_SOLDER && modes.solder.error);
  uint8_t on=alarm?(now%1000u<100u):target_beep_active || (full && now-charge_beep_start<150u);
  if(PSU_BUZZER_ENABLED)HAL_GPIO_WritePin(GPIOC,GPIO_PIN_14,on==PSU_BUZZER_ACTIVE_HIGH?GPIO_PIN_SET:GPIO_PIN_RESET);
  unlock(key);
}
static void foreground_service(void){
  uint32_t now=HAL_GetTick();
  inputs(now);usb_poll(now);buzzer_update(HAL_GetTick());
  last_ui=HAL_GetTick();
  if(heartbeat!=last_heartbeat){last_heartbeat=heartbeat;IWDG->KR=0xAAAAu;}
}
void PsuApp_DisplayProgress(void){
  if(display_active && HAL_GetTick()-last_ui>=5u)foreground_service();
}
void PsuApp_Poll(void) {
  static uint32_t last_draw, notice_until;
  foreground_service();
  uint32_t now = HAL_GetTick();
  if (save_pending && !menu.editing && !PsuModes_Busy(&modes,&control) && !(request & 8u) &&
      discharge.state != PSU_D_WAIT && discharge.state != PSU_D_ACTIVE &&
      (!discharge.fired || now - discharge.last_pulse >= (uint32_t)control.settings.discharge_interval)) {
    /* Stop the actuator ISR before shutdown, so it cannot re-enable healthy
       standby between EmergencyOff and the Flash write. */
    uint32_t key = lock(); HAL_TIM_Base_Stop_IT(&htim3); PsuApp_EmergencyOff(); unlock(key);
    HAL_ADC_Stop_DMA(&hadc1);
    saved_notice = PsuStorage_SaveUI(view.presets,&control.settings,menu.display|(menu.solder_display<<1)|(control.input_nominal_v<<2)|(menu.light_theme<<8)) ? 1 : 2;
    key = lock(); adc_mean.sequence = adc_consumed = 0; control.adc_age_ms = 10000; control.ready_ms = 0; request &= ~8u; unlock(key);
    if (HAL_ADC_Start_DMA(&hadc1, (uint32_t *)adc_dma, sizeof(adc_dma)/sizeof(adc_dma[0])) != HAL_OK || HAL_TIM_Base_Start_IT(&htim3) != HAL_OK) Error_Handler();
    if(remote_phase==3){remote_error=saved_notice==1?0:"flash_failed";remote_phase=2;}
    save_pending = 0; notice_until = HAL_GetTick() + 2000; now = HAL_GetTick();
  }
  if ((int32_t)(now - notice_until) >= 0) saved_notice = 0;
  if (now - last_draw >= 100u) {
    uint32_t started=HAL_GetTick();PsuApp_Snapshot(&display_view);
    /* Show LAB ramp progress without changing the physical relay early. */
    if(display_view.modes.lab_pending){
      display_view.modes.mode=PSU_MODE_LAB;
      display_view.control.soft_off=1;
    }
    display_active=1;PsuDisplay_Update(&display_view);display_active=0;
    uint32_t elapsed=HAL_GetTick()-started;
    if(elapsed>max_display_ms)max_display_ms=elapsed;
    last_draw=now=HAL_GetTick(); /* Avoid back-to-back redraws after a slow frame. */
  }
  buzzer_update(now);
  if (heartbeat != last_heartbeat) { last_heartbeat = heartbeat; IWDG->KR = 0xAAAAu; }
}
