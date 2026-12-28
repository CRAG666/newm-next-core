#ifndef WM_UPLOAD_H
#define WM_UPLOAD_H

/*
 * NVIDIA's driver keeps up to 30 MB mapped for the pixels of textures. With immutable ones, filled through a small buffer,
 * it does not - this also applies to those of wlroots, see --wrap in meson.build. To be called with a current context
 */
void wm_upload_init();

#endif
