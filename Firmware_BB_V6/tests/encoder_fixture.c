/* Exercise the real input path with reversible counter noise and wrap. */
#define test_main application_tests_not_run
#include "app_fixture.c"
#undef test_main
static float voltage(void){PsuView s;PsuApp_Snapshot(&s);return s.control.voltage_set;}
static int close_v(float a,float b){return a>b-0.001f && a<b+0.001f;}
int test_main(void){
  PsuView s;
  hadc1.Instance=ADC1;hadc2.Instance=ADC2;htim1.Instance=TIM1;
  htim2.Instance=TIM2;htim3.Instance=TIM3;htim4.Instance=TIM4;
  TIM1->ARR=PSU_PWM_PERIOD;TIM1->CCMR1=TIM_CCMR1_OC1PE|TIM_CCMR1_OC2PE;
  hadc1.Init.ExternalTrigConv=ADC_SOFTWARE_START;hadc1.Init.ContinuousConvMode=ENABLE;
  PsuApp_Init();run(0,160);tap(GPIO_PIN_7);
  float base=voltage();CHECK(close_v(base,12.0f));
  /* A complete detent-sized spike that reverses must never reach setpoint. */
  for(unsigned n=0;n<12;++n){
    TIM2->CNT=(uint16_t)(TIM2->CNT-4);run(0,1);CHECK(close_v(voltage(),base));
    TIM2->CNT=(uint16_t)(TIM2->CNT+4);run(0,8);CHECK(close_v(voltage(),base));
  }
  /* Bounce around a real detent: emit once, with no reverse step. */
  TIM2->CNT=(uint16_t)(TIM2->CNT-4);run(0,1);
  TIM2->CNT=(uint16_t)(TIM2->CNT+1);run(0,1);
  TIM2->CNT=(uint16_t)(TIM2->CNT-1);run(0,8);
  CHECK(close_v(voltage(),base+0.01f));run(0,50);CHECK(close_v(voltage(),base+0.01f));
  TIM2->CNT=(uint16_t)(TIM2->CNT+4);run(0,8);CHECK(close_v(voltage(),base));
  /* Half steps alone do not change the target, but two form one click. */
  TIM2->CNT=(uint16_t)(TIM2->CNT-2);run(0,8);CHECK(close_v(voltage(),base));
  TIM2->CNT=(uint16_t)(TIM2->CNT-2);run(0,8);CHECK(close_v(voltage(),base+0.01f));
  TIM2->CNT=(uint16_t)(TIM2->CNT+4);run(0,8);CHECK(close_v(voltage(),base));
  /* Continuous fast turning updates within the bounded 20 ms window. */
  for(unsigned n=0;n<32;++n){TIM2->CNT=(uint16_t)(TIM2->CNT-1);run(0,1);if(n==24)CHECK(voltage()>base);}
  run(0,8);CHECK(close_v(voltage(),base+0.08f));
  TIM2->CNT=(uint16_t)(TIM2->CNT+32);run(0,8);CHECK(close_v(voltage(),base));
  /* No output is enabled by encoder activity. */
  PsuApp_Snapshot(&s);CHECK(!s.control.enabled && !s.control.fault);
  return 0;
}
