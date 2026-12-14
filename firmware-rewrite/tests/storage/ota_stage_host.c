/* bsp/ota_stage.c as it is, plus the one thing a power cut does to it. */
#include "../../bsp/ota_stage.c"

#if BOOT_CODE(STORAGE_WRITES)
void ota_stage_test_forget(void)
{
  memset(&g_run, 0, sizeof(g_run));
  g_run.fd = -1;
}
#endif
