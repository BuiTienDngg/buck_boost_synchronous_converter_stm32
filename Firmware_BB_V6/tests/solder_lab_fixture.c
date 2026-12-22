/* Exercise physical hold/menu requests with real application/control code.
 * Vout is explicitly supplied by this fixture: there is no analog plant. */
#define TEST_FACTORY_CONFIG 1
#define test_main application_tests_not_run
#include "app_fixture.c"
#undef test_main
static PsuView s;
static void snapshot(void){PsuApp_Snapshot(&s);}
static void start_solder(void){
  hadc1.Instance=ADC1;hadc2.Instance=ADC2;htim1.Instance=TIM1;
  htim2.Instance=TIM2;htim3.Instance=TIM3;htim4.Instance=TIM4;
  TIM1->ARR=PSU_PWM_PERIOD;TIM1->CCMR1=TIM_CCMR1_OC1PE|TIM_CCMR1_OC2PE;
  hadc1.Init.ExternalTrigConv=ADC_SOFTWARE_START;hadc1.Init.ContinuousConvMode=ENABLE;
  vout_code=current_code=0;tip_code=1273;vin_code=1295;ntc=3413;
  PsuApp_Init();run(0,160);run(GPIO_PIN_13,730);run(0,60);
  snapshot();CHECK(s.modes.mode==PSU_MODE_SOLDER && s.modes.solder_request);
  vout_code=971;
  for(unsigned k=0;k<1800;++k){run(0,1);snapshot();if(s.hardware.heater)break;}
  CHECK(s.control.enabled && s.hardware.heater && !s.control.fault);
  CHECK(GPIOC->ODR&GPIO_PIN_15);
}
static void request_lab(void){
  run(GPIO_PIN_13,30);snapshot();
  CHECK(!s.hardware.heater && !TIM4->CCR4 && !s.modes.solder_request);
  CHECK(s.control.enabled && s.control.soft_off && s.control.reference_v<18.0f);
  CHECK(s.modes.mode==PSU_MODE_SOLDER && (GPIOC->ODR&GPIO_PIN_15));
  run(GPIO_PIN_13,700);run(0,35);snapshot();
  CHECK(s.modes.lab_pending && s.modes.mode==PSU_MODE_SOLDER && s.control.soft_off);
  CHECK(!s.hardware.heater && !TIM4->CCR4 && (GPIOC->ODR&GPIO_PIN_15));
}
static void wait_source_off(void){
  run(0,300);snapshot();
  CHECK(!s.control.enabled && !s.control.soft_off && !s.hardware.heater);
  CHECK(s.modes.lab_pending && s.modes.mode==PSU_MODE_SOLDER && s.control.vout_raw>17.9f);
  CHECK(GPIOC->ODR&GPIO_PIN_15);
  CHECK(!(TIM1->BDTR&TIM_BDTR_MOE) && !TIM1->CCR1 && !TIM1->CCR2);
}
int test_main(void){
  start_solder();request_lab();wait_source_off();
  /* Reference zero does not authorize routing a charged output to LAB. */
  vout_code=90;run(0,40);snapshot();
  CHECK(s.control.vout_raw>1.5f && s.modes.lab_pending && (GPIOC->ODR&GPIO_PIN_15));
  vout_code=0;run(0,10);snapshot();CHECK(s.modes.lab_pending);
  vout_code=90;run(0,3);snapshot();CHECK(!s.modes.lab_low_ms && s.modes.lab_pending);
  vout_code=75;run(0,18);snapshot();CHECK(s.modes.mode==PSU_MODE_SOLDER && s.modes.lab_pending);
  run(0,6);snapshot();
  CHECK(s.modes.mode==PSU_MODE_LAB && !s.control.enabled && !s.modes.lab_pending);
  CHECK(!(GPIOC->ODR&GPIO_PIN_15) && !s.hardware.heater);
  CHECK(s.control.voltage_set==5.0f && s.control.current_set==1.0f);
  CHECK(s.discharge_state==PSU_D_IDLE && !s.discharge_pulses);
  run(0,300);snapshot();CHECK(!s.control.enabled);

  /* No load: timeout holds the SOLDER route, never uses the heater as drain. */
  start_solder();request_lab();wait_source_off();run(0,10000);snapshot();
  CHECK(!s.modes.lab_pending && s.modes.solder.error==PSU_SOL_RAIL_TIMEOUT && !s.control.enabled);
  CHECK(s.modes.mode==PSU_MODE_SOLDER && (GPIOC->ODR&GPIO_PIN_15));
  CHECK(!s.hardware.heater && !TIM4->CCR4 && !(TIM1->BDTR&TIM_BDTR_MOE));
  CHECK(!s.discharge_pulses);
  vout_code=0;run(0,100);snapshot();CHECK(s.modes.mode==PSU_MODE_SOLDER);
  /* A new explicit hold can retry with the output now discharged. */
  run(GPIO_PIN_13,760);run(0,60);snapshot();
  CHECK(s.modes.mode==PSU_MODE_LAB && !s.control.enabled && !s.modes.solder.error);

  /* Emergency OFF cancels the pending mode change and retains routing. */
  start_solder();request_lab();
  const uint8_t off[]="!\n";PsuApp_UsbRx(off,2);run(0,40);snapshot();
  CHECK(!s.modes.lab_pending && !s.control.enabled && !s.hardware.heater);
  CHECK(s.modes.mode==PSU_MODE_SOLDER && (GPIOC->ODR&GPIO_PIN_15));
  vout_code=0;run(0,100);snapshot();CHECK(s.modes.mode==PSU_MODE_SOLDER);

  /* ADC fault never completes a queued transfer. */
  start_solder();request_lab();HAL_ADC_ErrorCallback(&hadc1);run(0,40);snapshot();
  CHECK(s.control.fault && !s.modes.lab_pending && !s.control.enabled);
  CHECK(s.modes.mode==PSU_MODE_SOLDER && (GPIOC->ODR&GPIO_PIN_15) && !s.hardware.heater);

  /* Menu LAB uses the same transition, without needing the hold shortcut. */
  start_solder();run(GPIO_PIN_4,1100);run(0,60);snapshot();CHECK(s.menu.page==PSU_MENU_ROOT);
  TIM2->CNT=(uint16_t)(TIM2->CNT-3*PSU_ENCODER_COUNTS);run(0,8);tap(GPIO_PIN_4);snapshot();
  CHECK(s.modes.lab_pending && s.control.soft_off && s.modes.mode==PSU_MODE_SOLDER);
  CHECK(!s.hardware.heater && (GPIOC->ODR&GPIO_PIN_15));
  run(0,1000);vout_code=0;run(0,30);snapshot();
  CHECK(s.modes.mode==PSU_MODE_LAB && !s.control.enabled && !(GPIOC->ODR&GPIO_PIN_15));
  /* Measured residual 1.39 V must allow LAB OFF, also when the rail
     falls faster than the commanded ramp. */
  start_solder();run(GPIO_PIN_13,30);vout_code=75;run(GPIO_PIN_13,1050);
  run(0,60);snapshot();
  CHECK(s.modes.mode==PSU_MODE_LAB && !s.control.enabled && !s.modes.lab_pending);
  CHECK(!s.hardware.heater && !s.discharge_pulses && !(GPIOC->ODR&GPIO_PIN_15));

  /* Current-only run-on with a cool NTC. 400 counts ~3.22 A. */
  ntc=3600;run(0,600);CHECK(!(GPIOB->ODR & FAN_Pin));
  current_code=400;run(0,5);CHECK(GPIOB->ODR & FAN_Pin);
  current_code=0;run(0,5000);CHECK(GPIOB->ODR & FAN_Pin);
  current_code=400;run(0,5);current_code=0;
  run(0,9999);CHECK(GPIOB->ODR & FAN_Pin);
  run(0,3);CHECK(!(GPIOB->ODR & FAN_Pin));
  /* In the thermal dead band a current-only request still expires. */
  ntc=3300;run(0,600);snapshot();
  CHECK(s.control.temp_c>25 && s.control.temp_c<30 && !(GPIOB->ODR & FAN_Pin));
  current_code=400;run(0,5);current_code=0;run(0,10002);
  CHECK(!(GPIOB->ODR & FAN_Pin));
  ntc=3100;current_code=400;run(0,600);current_code=0;
  run(0,10002);CHECK(GPIOB->ODR & FAN_Pin);
  ntc=3300;run(0,600);CHECK(GPIOB->ODR & FAN_Pin);
  ntc=3600;run(0,600);CHECK(!(GPIOB->ODR & FAN_Pin));
  ntc=0;run(0,30);CHECK(GPIOB->ODR & FAN_Pin);
  return 0;
}
