#ifndef _FRAME_BUFFER_H_
#define _FRAME_BUFFER_H_

//
// Frame Buffer Details
//
#define FB_WIDTH     FixedPcdGet32 (PcdFrameBufferWidth)
#define FB_HEIGHT    FixedPcdGet32 (PcdFrameBufferHeight)
#define FB_BPP       (FixedPcdGet8  (PcdFrameBufferColorDepth) / 8)
#define FB_DELAY_US  FixedPcdGet32 (PcdFrameBufferDelay)

//
// LK 给 NT35521 面板开的帧缓冲每行 2944 字节（736 像素，比 720 多 16 像素的补齐）。
// 画字必须按这个行距走，否则每行差 64 字节，整个画面是斜的。
// 与内核设备树 framebuffer@bf330000 的 stride 属性一致。
//
#define FB_ROW_BYTES 2944

//
// Frame Buffer Position
//
typedef struct {
  UINT32 XPos;
  UINT32 YPos;
} EFI_FRAME_BUFFER_POSITION;

#endif /* _FRAME_BUFFER_H_ */
