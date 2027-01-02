// QueueState[0..1] are ping-pong node counts. The remaining words span all levels.
#define CANDIDATE_COUNT 2
#define OVERFLOW 3
#define DRAW_COUNT 4
#define COMPACT_COUNT 5
#define NODE_THREADS 64
#define DISPATCH_WIDTH 65535

// Word 3 leaves the first draw command cleared until the traversal finishes.
// The final draw pass is then free to reuse the entire array.
#define DISPATCH_WORD 3
uint3 NodeDispatch(uint nodes)
{
    return uint3(min(nodes, uint(DISPATCH_WIDTH)), max(1u, (nodes + DISPATCH_WIDTH - 1) / DISPATCH_WIDTH), 1);
}

cbuffer cbTraversal
{
    uint gReadQueue; // 0/1 for traversal, 2 for the final draw arguments
    uint gQueueCapacity;
    uint gPartCapacity;
    uint gBatchSize;
};
