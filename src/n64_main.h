#ifndef __N64_MAIN_H_
#define __N64_MAIN_H_

#include <libdragon.h>

void N64_Init(void);
void N64_LoadConfig(void);
void N64_SaveConfig(void);

void Present(surface_t *surface);
void N64_WaitPresent(void);
#ifdef HIRES
bool N64_BeginBackFrame(bool allow_defer);
void N64_EndBackFrame(void);
void N64_PresentView(surface_t *surface);
void N64_ServicePresent(void);
void N64_WaitScreen(surface_t *surface);
#endif
void N64_CountAudio(uint32_t ticks);
void N64_BeginIdle(void);
void N64_EndIdle(void);

FILE *N64_ReadSave(void);
FILE *N64_WriteSave(void);

#endif

