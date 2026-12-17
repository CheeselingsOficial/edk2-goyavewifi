/**
  Key source for the Galaxy Tab E 7.0 (goyavewifi / SM-T113NU, SC8830 "Shark").

  Keys (from the downstream DTS node "keypad@f5208000", a 2 row x 3 column
  matrix, plus the "gpio_keys" node):

      key           row col   Linux code   UEFI mapping
      volume down    1   0    114 (0x72)   SCAN_DOWN
      volume up      0   0    115 (0x73)   SCAN_UP
      volume up (2)  0   2    115 (0x73)   SCAN_UP
      home           0   1    102 (0x66)   Enter  (acts as the "power/select" key)
      home (gpio)    GPIO 113, active low    Enter

  The previous implementation treated the Linux key codes (114/115) as GPIO
  bit numbers of the keypad controller ("1 << 114" is undefined), read an
  arbitrary register at KPD+4, never initialised the Volume Up context and
  used the kernel's virtual address (0xF5208000) instead of the physical
  address 0x40250000.
**/

#include <PiDxe.h>

#include <Library/KeypadDeviceImplLib.h>
#include <Library/KeypadDeviceHelperLib.h>
#include <Library/SprdGpioLib.h>
#include <Protocol/KeypadDevice.h>
#include <Library/IoLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiLib.h>

#include <Protocol/SimpleTextIn.h>

//
// SC8830 keypad controller (physical address).  Register offsets follow the
// Spreadtrum "sci-keypad" driver.
//
#define SPRD_KPD_BASE              0x40250000UL
#define KPD_KEY_STATUS             0x002C

//
// KPD_KEY_STATUS holds up to four key slots, one byte each. Verified on the
// tablet with Vol+ (row 0, col 2): idle byte 0x02 -> pressed byte 0x82.
//   bit 7    : key is DOWN (0 = released; the slot keeps the last position)
//   bits 6:4 : row
//   bits 2:0 : column
// (0x77 = empty slot.) Positions that are not in the key table are ignored.
//
#define KPD_SLOT_COUNT             4
#define KPD_SLOT_DOWN              0x80

// Set to 1 to print "K <KEY_STATUS> <INT_RAW>" whenever KEY_STATUS changes
#define KPD_DEBUG_PRINT            1

#define HOME_GPIO                  113     // gpio_keys: gpio 0x71, active low
#define NO_GPIO                    0xFFFF

typedef struct {
  UINT8   Row;
  UINT8   Col;
} MATRIX_POS;

typedef struct {
  KEY_CONTEXT  Context;
  UINT16       ScanCode;
  CHAR16       UnicodeChar;
  UINT8        NumPos;
  MATRIX_POS   Pos[2];
  UINT16       Gpio;                       // NO_GPIO if the key has none
} KEY_DEF;

STATIC KEY_DEF  mKeys[] = {
  // Volume Down
  {
    .ScanCode    = SCAN_DOWN,
    .UnicodeChar = 0,
    .NumPos      = 1,
    .Pos         = { { 1, 0 } },
    .Gpio        = NO_GPIO,
  },
  // Volume Up (two matrix positions in the DTS)
  {
    .ScanCode    = SCAN_UP,
    .UnicodeChar = 0,
    .NumPos      = 2,
    .Pos         = { { 0, 0 }, { 0, 2 } },
    .Gpio        = NO_GPIO,
  },
  // Home -> Enter
  {
    .ScanCode    = SCAN_NULL,
    .UnicodeChar = CHAR_CARRIAGE_RETURN,
    .NumPos      = 1,
    .Pos         = { { 0, 1 } },
    .Gpio        = NO_GPIO,   // HOME_GPIO read a constant 0 in tests; re-enable once verified
  },
};

STATIC
VOID
KeyDefInit (
  IN OUT KEY_DEF  *Key
  )
{
  LibKeyInitializeKeyContext (&Key->Context);
  Key->Context.KeyData.Key.ScanCode    = Key->ScanCode;
  Key->Context.KeyData.Key.UnicodeChar = Key->UnicodeChar;
}

RETURN_STATUS
EFIAPI
KeypadDeviceImplConstructor (
  VOID
  )
{
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (mKeys); Index++) {
    KeyDefInit (&mKeys[Index]);

    if (mKeys[Index].Gpio != NO_GPIO) {
      SprdGpioSetDirection (mKeys[Index].Gpio, FALSE);   // input
    }
  }

  return RETURN_SUCCESS;
}

EFI_STATUS
EFIAPI
KeypadDeviceImplReset (
  IN KEYPAD_DEVICE_PROTOCOL  *This
  )
{
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (mKeys); Index++) {
    KeyDefInit (&mKeys[Index]);
  }

  return EFI_SUCCESS;
}

/**
  Returns a bitmap of the matrix positions currently pressed.
  Bit (Row * 4 + Col) is set for a pressed (Row, Col).
**/
STATIC
UINT32
ReadMatrix (
  VOID
  )
{
  UINT32  Status;
  UINT32  Pressed;
  UINTN   Slot;
  UINT32  V;

  Status = MmioRead32 (SPRD_KPD_BASE + KPD_KEY_STATUS);

  //
  // All ones means the block is not clocked / the bus returned garbage.
  //
  if (Status == 0xFFFFFFFF) {
    return 0;
  }

  Pressed = 0;
  for (Slot = 0; Slot < KPD_SLOT_COUNT; Slot++) {
    V = (Status >> (8 * Slot)) & 0xFF;
    if ((V & KPD_SLOT_DOWN) != 0) {
      UINT32  Row = (V >> 4) & 0x7;
      UINT32  Col = V & 0x7;

      if (Row < 2 && Col < 4) {
        Pressed |= 1U << (Row * 4 + Col);
      }
    }
  }

 #if KPD_DEBUG_PRINT
  {
    STATIC UINT32  Last = 0xDEADBEEF;

    if (Status != Last) {
      Last = Status;
      Print (L"\r\nK %08x %08x\r\n", Status, MmioRead32 (SPRD_KPD_BASE + 0x8));
    }
  }
 #endif

  return Pressed;
}

EFI_STATUS
KeypadDeviceImplGetKeys (
  IN KEYPAD_DEVICE_PROTOCOL  *This,
  IN KEYPAD_RETURN_API       *KeypadReturnApi,
  IN UINT64                  Delta
  )
{
  UINT32   Matrix;
  UINTN    Index;
  UINTN    P;
  BOOLEAN  IsPressed;

  Matrix = ReadMatrix ();

  for (Index = 0; Index < ARRAY_SIZE (mKeys); Index++) {
    KEY_DEF  *Key = &mKeys[Index];

    IsPressed = FALSE;

    for (P = 0; P < Key->NumPos; P++) {
      if ((Matrix & (1U << (Key->Pos[P].Row * 4 + Key->Pos[P].Col))) != 0) {
        IsPressed = TRUE;
      }
    }

    if (!IsPressed && (Key->Gpio != NO_GPIO)) {
      // gpio_keys entry is active low
      IsPressed = !SprdGpioRead (Key->Gpio);
    }

    LibKeyUpdateKeyStatus (&Key->Context, KeypadReturnApi, IsPressed, Delta);
  }

  return EFI_SUCCESS;
}
