#ifndef N64_VIEW_H
#define N64_VIEW_H

#ifdef RDPVIEW
#include <stdbool.h>
#include <stdint.h>

void N64_ViewInit(void);
bool N64_ViewActive(void);
// Present detaches and fences the queued view with its own blit callback.
void N64_ViewDetach(void);
// CPU access before Present needs a synchronous fence instead.
void N64_ViewFinish(void);
void N64_ViewFill(uint8_t ceiling, uint8_t floor);
void N64_ViewSprite(int shapenum, int actx, int toppix, int scale, int height);
#endif

#endif
