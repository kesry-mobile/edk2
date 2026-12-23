/**
  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent

  DEBUG 构建的调试输出，改自上游 Silicon/Silicium/SiliciumPkg/Library/FrameBufferSerialPortLib：
    1. 按 LK 帧缓冲的真实行距（2944 字节）画字。上游按「宽 × 每像素字节数」算行距，
       在 V168 上每行差 64 字节，画面会斜。
    2. 写到屏幕的每个字节同时追加到 Linux ramoops 的控制台区（0x43F10000，64 KiB）。
       这块内存在 UEFI 的内存表里是不带缓存的，复位或进入内核时不需要回写。
       重启进 Linux 后读 /sys/fs/pstore/console-ramoops-0 即可拿到这次 UEFI 的日志。
       环形缓冲的格式与内核 persistent_ram 相同（签名 + 起点 + 长度 + 数据）。
**/

#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>

#include "FrameBuffer.h"
#include "Font.h"

//
// Linux ramoops 控制台区（内核设备树里的 ramoops 节点：0x43F10000，console-size 0x10000）
//
#define RAMOOPS_CONSOLE_BASE  0x43F10000
#define RAMOOPS_CONSOLE_SIZE  0x00010000
#define RAMOOPS_SIGNATURE     0x43474244

typedef struct {
  UINT32  Signature;
  INT32   Start;
  INT32   Size;
  // UINT8 Data[]
} RAMOOPS_BUFFER;

STATIC BOOLEAN  mPersistentLogReady = FALSE;

/**
  准备持久日志区：签名不对（第一次用，或内容被破坏）就重新建立。
  不清空旧内容，新的日志接在后面写，写满后覆盖最旧的。
**/
STATIC
VOID
PersistentLogInit (
  VOID)
{
  RAMOOPS_BUFFER  *Zone = (RAMOOPS_BUFFER *)(UINTN)RAMOOPS_CONSOLE_BASE;

  if (Zone->Signature != RAMOOPS_SIGNATURE) {
    ZeroMem (Zone, sizeof (*Zone));
    Zone->Signature = RAMOOPS_SIGNATURE;
  }

  mPersistentLogReady = TRUE;
}

/**
  把一段字节追加到持久日志区。
**/
VOID
PersistentLogWrite (
  IN CONST UINT8  *Buffer,
  IN UINTN        NumberOfBytes)
{
  RAMOOPS_BUFFER  *Zone = (RAMOOPS_BUFFER *)(UINTN)RAMOOPS_CONSOLE_BASE;
  UINT8           *Data = (UINT8 *)(Zone + 1);
  UINT32          Capacity = RAMOOPS_CONSOLE_SIZE - (UINT32)sizeof (RAMOOPS_BUFFER);
  UINT32          Start;
  UINT32          Size;
  UINTN           Index;

  if (!mPersistentLogReady) {
    PersistentLogInit ();
  }

  Start = (UINT32)Zone->Start;
  Size  = (UINT32)Zone->Size;

  if (Start >= Capacity) {
    Start = 0;
  }

  if (Size > Capacity) {
    Size = Capacity;
  }

  for (Index = 0; Index < NumberOfBytes; Index++) {
    Data[(Start + Size) % Capacity] = Buffer[Index];

    if (Size < Capacity) {
      Size++;
    } else {
      Start = (Start + 1) % Capacity;
    }
  }

  Zone->Start = (INT32)Start;
  Zone->Size  = (INT32)Size;
}

inline
STATIC
UINT8*
DrawPixel (
  IN UINT8  *Pixels,
  IN UINT32  PixelColor,
  IN UINT32  FontScale)
{
  UINT8 i;
  UINT8 j;
  UINT32 Color;

  // Repeat Action
  for (i = 0; i < FontScale; i++) {
    // Save Pixel Color
    Color = PixelColor;

    // Go theu each Byte
    for (j = 0; j < FB_BPP; j++) {
      // Update Pixel Color
      *Pixels++ = (UINT8)Color;

      // Shift Pixel Color
      Color >>= 8;
    }
  }

  return Pixels;
}

inline
STATIC
UINT8*
DrawRow (
  IN UINT8  *Pixels,
  IN UINT32  RowData,
  IN UINT32  FontScale,
  IN UINTN   Stride)
{
  UINT8  i;
  UINT8  j;
  UINT32 Data;

  // Repeat Action
  for (i = 0; i < FontScale; i++) {
    // Save Row Data
    Data = RowData;

    // Go thru each Pixel
    for (j = 0; j < FONT_WIDTH; j++) {
      // Set Pixel Color
      UINT32 PixelColor = (Data & 1) ? 0xFFFFFFFF : 0x00000000;

      // Draw Pixel Color
      Pixels = DrawPixel (Pixels, PixelColor, FontScale);

      // Shift Row
      Data >>= 1;
    }

    // Append Stride
    Pixels += Stride;
  }

  return Pixels;
}

VOID
DrawGlyph (
  IN UINT8  *Pixels,
  IN UINT64  Glyph,
  IN UINT32  FontScale)
{
  // Calculate Stride（到下一行同一列的距离）
  UINTN Stride = FB_ROW_BYTES - (FONT_WIDTH * FontScale) * FB_BPP;

  // Split Glyph
  UINT32 TopGlyph    = (UINT32)(Glyph >> 32);
  UINT32 BottomGlyph = (UINT32)Glyph;

  // Set Inital Row Data
  UINT32 RowData = TopGlyph;

  // Go thru each Row
  for (UINT8 Row = 0; Row < 12; Row++) {
    // Switch Row Data
    if (Row == 6) {
      RowData = BottomGlyph;
    }

    // Draw Row
    Pixels = DrawRow (Pixels, RowData, FontScale, Stride);

    // Shift to next Row
    RowData >>= FONT_WIDTH;
  }
}

VOID
AdvanceNewLine (
  IN EFI_PHYSICAL_ADDRESS       FbBase,
  IN UINT64                     FbLength,
  IN EFI_FRAME_BUFFER_POSITION *CurrentPosition,
  IN EFI_FRAME_BUFFER_POSITION  MaxPosition)
{
  // Wait
  MicroSecondDelay (FB_DELAY_US);

  // Update Position
  CurrentPosition->XPos  = 0;
  CurrentPosition->YPos += 1;

  // Verify Y Position
  if (CurrentPosition->YPos >= MaxPosition.YPos) {
    // Clear Frame Buffer
    ZeroMem ((VOID *)FbBase, FB_ROW_BYTES * FB_HEIGHT);

    // Reset X & Y Position
    CurrentPosition->XPos = 0;
    CurrentPosition->YPos = 0;
  }
}

UINT8
GetFontScale (
  VOID)
{
  UINT32 ShorterDimension;

  // Get Smaller Display Dimension
  ShorterDimension = (FB_WIDTH < FB_HEIGHT) ? FB_WIDTH : FB_HEIGHT;

  // Return Calculated Font Scale
  return (ShorterDimension < 426) ? 1 : (UINT8)(ShorterDimension / 426);
}

VOID
GetFbPositions (
  IN  EFI_PHYSICAL_ADDRESS        FbBase,
  IN  UINT64                      FbLength,
  IN  UINT8                       FontScale,
  OUT EFI_FRAME_BUFFER_POSITION **CurrentPosition,
  OUT EFI_FRAME_BUFFER_POSITION  *MaxPosition)
{
  EFI_FRAME_BUFFER_POSITION LocalMaxPosition;

  // Get Current Position
  *CurrentPosition = (EFI_FRAME_BUFFER_POSITION *)(FbBase + FbLength - sizeof (EFI_FRAME_BUFFER_POSITION));

  // Calculate Max Positions
  LocalMaxPosition.XPos = FB_WIDTH  / ((FONT_WIDTH  + 1) * FontScale);
  LocalMaxPosition.YPos = FB_HEIGHT / ((FONT_HEIGHT - 4) * FontScale);

  // Pass Max Position
  *MaxPosition = LocalMaxPosition;
}

VOID
WriteFrameBuffer (
  IN EFI_PHYSICAL_ADDRESS FbBase,
  IN UINT64               FbLength,
  IN UINT8                Character)
{
  EFI_FRAME_BUFFER_POSITION *CurrentPosition;
  EFI_FRAME_BUFFER_POSITION  MaxPosition;
  UINT8                     *Pixels;
  UINT64                     Glyph;
  UINT8                      GlyphFontScale;
  UINTN                      GlyphWidth;
  UINTN                      GlyphHeight;

  // Set Glyph Font
  STATIC CONST UINT64 GlyphFont[] = GLYPH_FONT;

  // Set Glyph Font Scale
  GlyphFontScale = GetFontScale ();

  // Get Frame Buffer Positions
  GetFbPositions (FbBase, FbLength, GlyphFontScale, &CurrentPosition, &MaxPosition);

  // Skip Invalid ACSII Characters
  if (Character >= 127) {
    return;
  }

  // Handle Control Characters
  if (Character < 32) {
    if (Character == '\n') {
      AdvanceNewLine (FbBase, FbLength, CurrentPosition, MaxPosition);
    } else if (Character == '\r') {
      CurrentPosition->XPos = 0;
    }

    return;
  }

  // Skip leading Spaces
  if (CurrentPosition->XPos == 0 && Character == ' ') {
    return;
  }

  // Translate ACSII Character
  Glyph = GlyphFont[Character - 32];

  // Calculate Glyph Dimension
  GlyphWidth  = (FONT_WIDTH  + 1) * GlyphFontScale;
  GlyphHeight = (FONT_HEIGHT - 4) * GlyphFontScale;

  // Set Glyph Pixels
  Pixels  = (VOID *)FbBase;
  Pixels += (UINTN)CurrentPosition->YPos * GlyphHeight * FB_ROW_BYTES;
  Pixels += (UINTN)CurrentPosition->XPos * GlyphWidth  * FB_BPP;

  // Draw Glyph
  DrawGlyph (Pixels, Glyph, GlyphFontScale);

  // Increase X Position
  CurrentPosition->XPos++;

  // Check Max X Position
  if (CurrentPosition->XPos >= MaxPosition.XPos) {
    AdvanceNewLine (FbBase, FbLength, CurrentPosition, MaxPosition);
  }
}

EFI_STATUS
GetFrameBufferMemory (
  OUT EFI_PHYSICAL_ADDRESS *Base,
  OUT UINT64               *Length)
{
  EFI_MEMORY_REGION_DESCRIPTOR FbRegion;

  // Locate "Display Reserved" Memory Region
  LocateMemoryRegionByName ("Display Reserved", &FbRegion);
  if (!FbRegion.Address && !FbRegion.Length) {
    return EFI_NOT_FOUND;
  }

  // Pass Frame Buffer Memory
  *Base   = FbRegion.Address;
  *Length = FbRegion.Length;

  return EFI_SUCCESS;
}

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8 *Buffer,
  IN UINTN  NumberOfBytes)
{
  EFI_STATUS           Status;
  EFI_PHYSICAL_ADDRESS FbBase;
  UINT64               FbLength;
  BOOLEAN              InterruptState;
  UINTN                i;

  // Append to the Persistent Log first
  PersistentLogWrite (Buffer, NumberOfBytes);

  // Get Frame Buffer Memory
  Status = GetFrameBufferMemory (&FbBase, &FbLength);
  if (EFI_ERROR (Status)) {
    return 0;
  }

  // Get Interrupts State
  InterruptState = ArmGetInterruptState ();

  // Disable Interrupts
  if (InterruptState) {
    ArmDisableInterrupts ();
  }

  // Write Debug Message to Frame Buffer
  for (i = 0; i < NumberOfBytes; i++) {
    WriteFrameBuffer (FbBase, FbLength, *Buffer++);
  }

  // Enable Interrupts
  if (InterruptState) {
    ArmEnableInterrupts ();
  }

  // Flush the visible part of the Frame Buffer
  WriteBackInvalidateDataCacheRange ((VOID *)FbBase, FB_ROW_BYTES * FB_HEIGHT);

  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8 *Buffer,
  IN  UINTN  NumberOfBytes)
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID)
{
  return FALSE;
}

EFI_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32 Control)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32 *Control)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64             *BaudRate,
  IN OUT UINT32             *ReceiveFifoDepth,
  IN OUT UINT32             *Timeout,
  IN OUT EFI_PARITY_TYPE    *Parity,
  IN OUT UINT8              *DataBits,
  IN OUT EFI_STOP_BITS_TYPE *StopBits)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortInitialize (
  VOID)
{
  STATIC CONST UINT8  LogHeader[] = "\r\n==== V168 UEFI ====\r\n";

  // Mark the Start of this Firmware Run in the Persistent Log
  PersistentLogInit ();
  PersistentLogWrite (LogHeader, sizeof (LogHeader) - 1);

  return EFI_SUCCESS;
}
