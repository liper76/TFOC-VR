#pragma once
#include <d3d9.h>

// True stereo Z-tested D3D9 3D world-space renderer for TFOC-VR SDK custom maps & character attachments.
bool SdkHasActiveRenderInstances();
void SdkRenderNoteSceneSurfaces(IDirect3DSurface9* colorRT, IDirect3DSurface9* depthDS);
void SdkRenderWorld3D(IDirect3DDevice9* dev);
void SdkRenderBeforeReset();
void SdkRenderAfterReset();
