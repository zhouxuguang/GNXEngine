#include "MeshletFrameWork.h"

int main(int argc, char* argv[])
{
    GNXEngine::WindowProps props("GNXEngine_Meshlet", 1280U, 720U);
    MeshletFrameWork app(props, argc > 1 ? argv[1] : "");
    app.RunLoop();
    return 0;
}
