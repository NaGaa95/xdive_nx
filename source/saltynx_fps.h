/* saltynx_fps.h -- SaltyNX / NX-FPS shared-memory FPS & resolution reporter.
 *
 * Exposes live frame rate (FPS, FPSavg, FPSticks, frameNumber) and rendering
 * resolutions (renderCalls / viewportCalls) directly to SaltyNX's shared
 * memory so Status Monitor Overlay (FPS Counter, FPS Graph, Full/Mini/Micro,
 * and Resolutions modes) works out of the box with xdive_nx.
 *
 * Protocol and NxFpsSharedBlock layout match upstream masagrator/SaltyNX &
 * masagrator/Status-Monitor-Overlay (sizeof(NxFpsSharedBlock) == 174).
 */
#ifndef SALTYNX_FPS_H
#define SALTYNX_FPS_H

#include <stdint.h>

/* Connect to SaltySD named port (if running), reserve an NxFpsSharedBlock in
 * its shared memory, and map it RW. Safe no-op if SaltyNX is not installed. */
void saltynx_fps_init(void);

/* Cleanly deactivate the shared block and unmap shared memory on exit. */
void saltynx_fps_shutdown(void);

/* Track GL viewport / FBO / draw activity on the render thread. */
void saltynx_fps_on_viewport(int w, int h);
void saltynx_fps_on_bind_fbo(unsigned fbo);
void saltynx_fps_on_draw(void);

/* Called once per presented frame inside eglSwapBuffers_log. */
void saltynx_fps_on_swap(int surf_w, int surf_h);

#endif /* SALTYNX_FPS_H */
