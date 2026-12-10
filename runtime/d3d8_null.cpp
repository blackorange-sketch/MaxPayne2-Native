// The renderer stand-in until the OpenGL ES backend exists: nothing is drawn, the game runs headless.
#include "d3d8.h"

namespace d3d8
{
namespace backend
{
void init() {}
void resize(uint32_t, uint32_t) {}
void clear(uint32_t, uint32_t, uint32_t, uint32_t, float, uint32_t) {}
void draw(const DrawCall&) {}
void present() {}
bool paced() { return false; }
void destroy(Obj*) {}
void destroyShader(Shader*) {}
}
}
