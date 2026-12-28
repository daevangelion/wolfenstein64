#ifndef __N64_MAIN_H_
#define __N64_MAIN_H_

#include <libdragon.h>

void N64_Init(void);
void N64_LoadConfig(void);
void N64_SaveConfig(void);

void Present(surface_t *surface);
void N64_WaitPresent(void);
void N64_CountAudio(uint32_t ticks);
void N64_BeginIdle(void);
void N64_EndIdle(void);

FILE *N64_ReadSave(void);
FILE *N64_WriteSave(void);

#endif

