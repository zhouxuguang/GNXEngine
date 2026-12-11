#ifndef GNX_SURFACE_INDEXED_DRAW_COMMAND_HLSL
#define GNX_SURFACE_INDEXED_DRAW_COMMAND_HLSL

// Layout matches RenderCore::DrawIndexedIndirectCommand.
struct IndexedDrawCommand
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

IndexedDrawCommand MakeIndexedDrawCommand(uint indexCount, uint instanceCount, uint firstInstance)
{
    IndexedDrawCommand command;
    command.indexCount = indexCount;
    command.instanceCount = instanceCount;
    command.firstIndex = 0;
    command.vertexOffset = 0;
    command.firstInstance = firstInstance;
    return command;
}

#endif
