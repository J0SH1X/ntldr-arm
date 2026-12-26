/*
 * NtLdrArm - UEFI replacement for NTLDR/osloader on ARM32.
 *
 *  - memory map      -> NT memory descriptors            (replaces INT 15h E820)
 *  - BlockIo / FS    -> ARC-style disk info + file read  (replaces INT 13h + ArcOpen/ArcRead)
 *  - GOP             -> linear framebuffer for boot video (replaces INT 10h)
 *  - PE loader       -> map + relocate ntoskrnl           (lib/peldr.c)
 *  - LOADER_PARAMETER_BLOCK (arc.h:2079), ExitBootServices, jump to KiSystemStartup
 */
#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/BlockIo.h>
#include <Guid/Acpi.h>
#include <Guid/SmBios.h>
#include <IndustryStandard/SmBios.h>
#include <IndustryStandard/Acpi60.h>
#include <Library/IoLib.h>
#include <Library/DevicePathLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Guid/FileInfo.h>
#include <IndustryStandard/PeImage.h>
#include "Hive.h"

/* ---- memory for whatever the kernel gets to see ----
 * The kernel reads the loader block through an identity map of the RAM below LOW_LIMIT; above it are the user addresses of the
 * system process (ntdll) and, from 2 GB on, kernel space. The firmware hands memory out from the top, which on a machine with
 * more than 1 GB is out of reach. So nothing here comes from the firmware's pool. */
#define LOW_LIMIT 0x60000000u
/* A machine without RAM down there (Tegra 3: all of it from 2 GB on): the kernel sees the first 512 MB of the RAM at HIGH_VA instead.
 * The loader uses the same addresses from the start (MapWindow puts them into the firmware's page table), so pointers need no translation.
 * Pointers in what the kernel gets are virtual; page tables, images (PhysBase) and memory descriptors are physical. */
#define HIGH_RAM  0x80000000u
#define HIGH_VA   0x20000000u
#define HIGH_SIZE 0x20000000u
STATIC UINT32 gBias;                                       /* physical - virtual */
#define PhysLimit() (gBias ? HIGH_RAM + HIGH_SIZE : LOW_LIMIT)
STATIC EFI_STATUS LowAllocate (EFI_MEMORY_TYPE Type, UINTN Pages, EFI_PHYSICAL_ADDRESS *Pa)
{
  *Pa = PhysLimit () - 1;
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, Type, Pages, Pa))) return EFI_OUT_OF_RESOURCES;
  return gBias && *Pa < HIGH_RAM ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
}
STATIC VOID *LowPages (UINTN Pages)
{
  EFI_PHYSICAL_ADDRESS A;
  if (Pages == 0) Pages = 1;
  return EFI_ERROR (LowAllocate (EfiLoaderData, Pages, &A)) ? NULL : (VOID *)(UINTN)((UINT32)A - gBias);
}
STATIC VOID *LowPool (UINTN Size)                          /* never freed: the kernel takes it all back later */
{
  STATIC UINT8 *Next; STATIC UINTN Left; VOID *R;
  Size = (Size + 15) & ~(UINTN)15;
  if (Size >= 0x8000) return LowPages (EFI_SIZE_TO_PAGES (Size));
  if (Size > Left) { Next = LowPages (16); Left = Next ? 0x10000 : 0; if (Next == NULL) return NULL; }
  R = Next; Next += Size; Left -= Size;
  return R;
}
STATIC VOID *LowZeroPool (UINTN Size) { VOID *R = LowPool (Size); if (R) SetMem (R, Size, 0); return R; }
#define AllocateZeroPool LowZeroPool
#define FreePool(p) do { } while (0)

/* ---- NT structures (32-bit layout, matches public/internal/base/inc/arc.h) ---- */
typedef struct _LE { struct _LE *Flink, *Blink; } LE;
STATIC VOID LeInit (LE *H) { H->Flink = H->Blink = H; }
STATIC VOID LeInsertTail (LE *H, LE *E) { E->Flink = H; E->Blink = H->Blink; H->Blink->Flink = E; H->Blink = E; }

typedef enum { LoaderExceptionBlock, LoaderSystemBlock, LoaderFree, LoaderBad, LoaderLoadedProgram,
               LoaderFirmwareTemporary, LoaderFirmwarePermanent, LoaderOsloaderHeap, LoaderOsloaderStack,
               LoaderSystemCode, LoaderHalCode, LoaderBootDriver,
               LoaderConsoleInDriver, LoaderConsoleOutDriver, LoaderStartupDpcStack, LoaderStartupKernelStack, LoaderStartupPanicStack,
               LoaderStartupPcrPage, LoaderStartupPdrPage, LoaderRegistryData, LoaderMemoryData, LoaderNlsData } NT_MEM_TYPE;
typedef struct { LE ListEntry; UINT32 MemoryType, BasePage, PageCount; } NT_MDL;

typedef struct { UINT16 Length, MaximumLength; UINT32 Buffer; } NT_USTR;
typedef struct { LE InLoadOrderLinks; UINT32 ExceptionTable, ExceptionTableSize, GpValue, NonPagedDebugInfo; UINT32 DllBase, EntryPoint, SizeOfImage; NT_USTR FullDllName, BaseDllName; UINT32 Flags; UINT16 LoadCount, Unused5; UINT32 SectionPointer, CheckSum, LoadedImports, PatchInformation; UINT32 PhysBase; } NT_LDR_ENTRY;

typedef struct { LE Link; NT_USTR FilePath, RegistryPath; NT_LDR_ENTRY *LdrEntry; } NT_BOOT_DRIVER;
typedef struct { VOID *Ansi, *Oem, *UnicodeCase; UINT32 AnsiLen, OemLen, CaseLen; } NT_NLS;
typedef struct { UINT32 FbBase, Width, Height, Stride; } NT_BOOTVID_EXT;   /* our Extension block */
typedef struct { LE ListEntry; UINT32 Signature; CHAR8 *ArcName; UINT32 CheckSum; UINT8 ValidPartitionTable, xInt13, IsGpt, Reserved; UINT8 GptSignature[16]; } NT_ARC_DISK;

typedef struct {
  LE LoadOrderListHead, MemoryDescriptorListHead, BootDriverListHead;
  UINT32 KernelStack, Prcb, Process, Thread, RegistryLength;
  VOID *RegistryBase, *ConfigurationRoot;
  CHAR8 *ArcBootDeviceName, *ArcHalDeviceName, *NtBootPathName, *NtHalPathName, *LoadOptions;
  VOID *NlsData, *ArcDiskInformation, *OemFontFile, *SetupLoaderBlock, *Extension;
  UINT32 Magic;
} NT_LPB;
#define LPB_MAGIC 0x4E54424C  /* 'NTBL' */

/* ---- file + disk layer (ArcOpen/ArcRead equivalents) ---- */
STATIC EFI_FILE_PROTOCOL *gRoot;
volatile UINT32 gWaitForDebugger = 1;   /* cleared by the debugger */

STATIC EFI_STATUS ReadFile (CHAR16 *Path, VOID **Buf, UINTN *Size)
{
  EFI_FILE_PROTOCOL *F; UINT8 Info[256]; UINTN InfoSz = sizeof Info;
  EFI_STATUS S = gRoot->Open (gRoot, &F, Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (S)) return S;
  S = F->GetInfo (F, &gEfiFileInfoGuid, &InfoSz, Info);
  if (EFI_ERROR (S)) { F->Close (F); return S; }
  *Size = (UINTN)((EFI_FILE_INFO *)Info)->FileSize;
  *Buf = LowPages (EFI_SIZE_TO_PAGES (*Size));
  if (*Buf == NULL) { F->Close (F); return EFI_OUT_OF_RESOURCES; }
  S = F->Read (F, Size, (UINT8 *)*Buf + gBias);              /* the firmware may give the address to a DMA engine */
  F->Close (F);
  return S;
}

/* ARC disk information: MBR signature + checksum of every physical disk */
STATIC BOOLEAN IsQsd8250 (VOID);
/* the header of the SMBIOS table, copied into pool. A firmware may have the 64-bit header of SMBIOS 3 only: NT knows the one of version 2 */
STATIC VOID *SmbiosHeader (VOID)
{
  SMBIOS_TABLE_ENTRY_POINT *E, *N = AllocateZeroPool (sizeof *N); SMBIOS_TABLE_3_0_ENTRY_POINT *E3;
  if (!EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiSmbiosTableGuid, (VOID **)&E))) CopyMem (N, E, sizeof *N);
  else if (!EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiSmbios3TableGuid, (VOID **)&E3)) && E3->TableMaximumSize <= 0xFFFF && E3->TableAddress < BASE_4GB) {
    CopyMem (N->AnchorString, "_SM_", 4); CopyMem (N->IntermediateAnchorString, "_DMI_", 5); N->EntryPointLength = sizeof *N;
    N->MajorVersion = E3->MajorVersion; N->MinorVersion = E3->MinorVersion; N->TableLength = (UINT16)E3->TableMaximumSize; N->TableAddress = (UINT32)E3->TableAddress;
    N->IntermediateChecksum = CalculateCheckSum8 ((UINT8 *)N + 16, sizeof *N - 16);
    N->EntryPointStructureChecksum = CalculateCheckSum8 ((UINT8 *)N, sizeof *N);
  } else return NULL;
  Print (L"  SMBIOS: %u bytes at 0x%08x\n", N->TableLength, N->TableAddress);
  return N;
}
/* ---- the board: what the firmware's device tree says ("compatible" of its root, the most exact name first) ---- */
STATIC CHAR8 gBoard[256] = "";                       /* all the names, each with its 0; none: a firmware without a device tree */
STATIC UINTN gBoardSize = 0;
STATIC UINT32 FdtWord (CONST UINT8 *P) { return (UINT32)P[0] << 24 | P[1] << 16 | P[2] << 8 | P[3]; }
STATIC VOID FindBoard (VOID)
{
  STATIC EFI_GUID Guid = { 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } };
  UINT8 *T;
  if (EFI_ERROR (EfiGetSystemConfigurationTable (&Guid, (VOID **)&T)) || FdtWord (T) != 0xD00DFEED) return;
  UINT8 *End = T + FdtWord (T + 4), *P = T + FdtWord (T + 8); CONST CHAR8 *Names = (CHAR8 *)T + FdtWord (T + 12);
  for (UINTN Depth = 0; P + 12 <= End; ) {
    UINT32 Token = FdtWord (P); P += 4;
    if (Token == 4) continue;                         /* nothing */
    if (Token == 1 && Depth++ == 0) { P += (AsciiStrLen ((CHAR8 *)P) + 4) & ~(UINTN)3; continue; }
    if (Token != 3) return;                           /* the properties of the root come before its first child */
    UINT32 Size = FdtWord (P);
    if (AsciiStrCmp (Names + FdtWord (P + 4), "compatible") == 0) {
      if (Size == 0 || Size > sizeof gBoard || P[8 + Size - 1] != 0) return;
      CopyMem (gBoard, P + 8, gBoardSize = Size);
      Print (L"board: %a\n", gBoard);
      return;
    }
    P += 8 + ((Size + 3) & ~3u);
  }
}
/* ---- ACPI tables of a board whose firmware has none: \\ACPI\\<name of the board>.aml on the boot volume, one table after the other (FADT, MADT, DSDT, ...).
   The pointers between them are made here ---- */
STATIC VOID *BoardAcpiTables (VOID)
{
  UINT8 *File = NULL; UINTN Size = 0, i, Used = 0; EFI_PHYSICAL_ADDRESS Pa; CHAR16 Path[96];
  for (i = 0; i < gBoardSize && File == NULL; i += AsciiStrLen (gBoard + i) + 1) {
    UnicodeSPrint (Path, sizeof Path, L"\\ACPI\\%a.aml", gBoard + i);
    if (EFI_ERROR (ReadFile (Path, (VOID **)&File, &Size))) File = NULL;
  }
  if (File == NULL || Size > SIZE_64KB || EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiACPIReclaimMemory, EFI_SIZE_TO_PAGES (Size + SIZE_4KB), &Pa)) || Pa >= BASE_4GB) return NULL;
  UINT8 *M = (UINT8 *)(UINTN)Pa; SetMem (M, Size + SIZE_4KB, 0);
  EFI_ACPI_DESCRIPTION_HEADER *X = (EFI_ACPI_DESCRIPTION_HEADER *)(M + 64), *Fadt = NULL, *Dsdt = NULL;     /* RSDP, XSDT, then the tables */
  UINT64 *Entry = (UINT64 *)(X + 1); UINTN Count = 0;
  Used = 512;
  for (i = 0; i + sizeof *X <= Size && Count < 32; ) {
    EFI_ACPI_DESCRIPTION_HEADER *H = (EFI_ACPI_DESCRIPTION_HEADER *)(M + Used); UINT32 Length;
    CopyMem (&Length, File + i + 4, 4);
    if (Length < sizeof *X || Length > Size - i || Used + Length > Size + SIZE_4KB) { Print (L"  %s: not a list of tables\n", Path); return NULL; }
    CopyMem (H, File + i, Length); i += Length; Used = (Used + Length + 15) & ~(UINTN)15;
    if (H->Signature == EFI_ACPI_6_0_DIFFERENTIATED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE) { Dsdt = H; continue; }
    if (H->Signature == EFI_ACPI_6_0_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) Fadt = H;
    WriteUnaligned64 (Entry + Count++, (UINTN)H);
  }
  if (Fadt == NULL || Dsdt == NULL || Fadt->Length < sizeof (EFI_ACPI_6_0_FIXED_ACPI_DESCRIPTION_TABLE)) { Print (L"  %s: no FADT or DSDT\n", Path); return NULL; }
  ((EFI_ACPI_6_0_FIXED_ACPI_DESCRIPTION_TABLE *)Fadt)->Dsdt = (UINT32)(UINTN)Dsdt;
  WriteUnaligned64 ((UINT64 *)&((EFI_ACPI_6_0_FIXED_ACPI_DESCRIPTION_TABLE *)Fadt)->XDsdt, (UINTN)Dsdt);
  Fadt->Checksum = 0; Fadt->Checksum = CalculateCheckSum8 ((UINT8 *)Fadt, Fadt->Length);
  X->Signature = EFI_ACPI_6_0_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE; X->Length = (UINT32)(sizeof *X + Count * 8); X->Revision = 1;
  CopyMem (X->OemId, Fadt->OemId, 6); X->OemTableId = Fadt->OemTableId; X->Checksum = CalculateCheckSum8 ((UINT8 *)X, X->Length);
  EFI_ACPI_6_0_ROOT_SYSTEM_DESCRIPTION_POINTER *Rsdp = (VOID *)M;
  Rsdp->Signature = EFI_ACPI_6_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE; Rsdp->Revision = 2; Rsdp->Length = sizeof *Rsdp; Rsdp->XsdtAddress = (UINTN)X;
  CopyMem (Rsdp->OemId, Fadt->OemId, 6);
  Rsdp->Checksum = CalculateCheckSum8 ((UINT8 *)Rsdp, 20); Rsdp->ExtendedChecksum = CalculateCheckSum8 ((UINT8 *)Rsdp, sizeof *Rsdp);
  Print (L"  ACPI: %s\n", Path);
  return Rsdp;
}
/* ---- ACPI tables of QEMU's virt machine: its 32-bit firmware does not install them, so take them from fw_cfg the way
   edk2's QemuFwCfgAcpiPlatformDxe does (etc/table-loader is a small script: allocate, add pointer, add checksum) ---- */
#define FWCFG_BASE 0x09020000u
STATIC UINT32 Be32 (UINT32 V) { return SwapBytes32 (V); }
STATIC VOID FwCfgSelect (UINT16 Key) { MmioWrite16 (FWCFG_BASE + 8, SwapBytes16 (Key)); }
STATIC VOID FwCfgRead (VOID *Buf, UINTN Len) { UINT8 *B = Buf; while (Len--) *B++ = MmioRead8 (FWCFG_BASE); }
typedef struct { UINT32 Size; UINT16 Select, Reserved; CHAR8 Name[56]; } FWCFG_FILE;
#pragma pack(1)
typedef struct { UINT32 Cmd; union { struct { CHAR8 File[56]; UINT32 Align; UINT8 Zone; } Alloc; struct { CHAR8 Pointer[56], Pointee[56]; UINT32 Offset; UINT8 Size; } Ptr;
                 struct { CHAR8 File[56]; UINT32 Result, Start, Length; } Sum; UINT8 Pad[124]; } u; } TABLE_CMD;
#pragma pack()
STATIC BOOLEAN FwCfgFind (CONST CHAR8 *Name, FWCFG_FILE *F)
{
  UINT32 N; FwCfgSelect (0x19); FwCfgRead (&N, 4);
  for (N = Be32 (N); N != 0; N--) { FwCfgRead (F, sizeof *F); if (AsciiStrCmp (F->Name, Name) == 0) { F->Size = Be32 (F->Size); F->Select = SwapBytes16 (F->Select); return TRUE; } }
  return FALSE;
}
STATIC VOID *QemuAcpiTables (VOID)
{
  struct { CHAR8 Name[56]; UINT8 *Data; UINT32 Size; } Blob[16]; UINTN Blobs = 0; CHAR8 Sig[4]; FWCFG_FILE F; VOID *Rsdp = NULL;
  FwCfgSelect (0); FwCfgRead (Sig, 4);
  if (CompareMem (Sig, "QEMU", 4) != 0 || !FwCfgFind ("etc/table-loader", &F)) return NULL;
  UINT32 Count = F.Size / sizeof (TABLE_CMD); TABLE_CMD *Cmds = LowPool (F.Size);
  if (Cmds == NULL) return NULL;
  FwCfgSelect (F.Select); FwCfgRead (Cmds, F.Size);
  for (UINT32 i = 0; i < Count; i++) {
    TABLE_CMD *C = &Cmds[i];
    if (C->Cmd == 1 && Blobs < 16 && FwCfgFind (C->u.Alloc.File, &F)) {
      EFI_PHYSICAL_ADDRESS Pa = 0x7FFFFFFF;
      if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiACPIReclaimMemory, EFI_SIZE_TO_PAGES (F.Size), &Pa))) return NULL;
      CopyMem (Blob[Blobs].Name, C->u.Alloc.File, 56); Blob[Blobs].Data = (UINT8 *)(UINTN)Pa; Blob[Blobs].Size = F.Size;
      FwCfgSelect (F.Select); FwCfgRead (Blob[Blobs].Data, F.Size);
      if (AsciiStrCmp (C->u.Alloc.File, "etc/acpi/rsdp") == 0) Rsdp = Blob[Blobs].Data;
      Blobs++;
    } else if (C->Cmd == 2) {
      UINT8 *D = NULL, *T = NULL; UINT64 V = 0;
      for (UINTN b = 0; b < Blobs; b++) { if (AsciiStrCmp (Blob[b].Name, C->u.Ptr.Pointer) == 0) D = Blob[b].Data; if (AsciiStrCmp (Blob[b].Name, C->u.Ptr.Pointee) == 0) T = Blob[b].Data; }
      if (D == NULL || T == NULL || C->u.Ptr.Size > 8) continue;
      CopyMem (&V, D + C->u.Ptr.Offset, C->u.Ptr.Size); V += (UINTN)T; CopyMem (D + C->u.Ptr.Offset, &V, C->u.Ptr.Size);
    } else if (C->Cmd == 3) {
      for (UINTN b = 0; b < Blobs; b++) if (AsciiStrCmp (Blob[b].Name, C->u.Sum.File) == 0) {
        UINT8 S = 0; for (UINT32 k = 0; k < C->u.Sum.Length; k++) S += Blob[b].Data[C->u.Sum.Start + k];
        Blob[b].Data[C->u.Sum.Result] = (UINT8)(Blob[b].Data[C->u.Sum.Result] - S);
      }
    }
  }
  FreePool (Cmds);
  return Rsdp;
}

STATIC VOID BuildArcDisks (LE *Head)
{
  EFI_HANDLE *H; UINTN N = 0, Idx = 0;
  LeInit (Head);
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &N, &H))) return;
  for (UINTN k2 = 0; k2 < 2 * N; k2++) {                       /* built-in disks first: rdisk(0) must not depend on a card in the slot */
    UINTN i = k2 % N; EFI_BLOCK_IO_PROTOCOL *Bio;
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiBlockIoProtocolGuid, (VOID **)&Bio))) continue;
    if (Bio->Media->LogicalPartition || !Bio->Media->MediaPresent || (Bio->Media->RemovableMedia != 0) != (k2 >= N)) continue;
    UINT32 Sector[128];
    if (EFI_ERROR (Bio->ReadBlocks (Bio, Bio->Media->MediaId, 0, 512, Sector))) continue;
    UINT32 Sum = 0; for (UINTN k = 0; k < 128; k++) Sum += Sector[k];
    NT_ARC_DISK *D = AllocateZeroPool (sizeof *D);
    CHAR8 *Name = AllocateZeroPool (64);
    AsciiSPrint (Name, 64, "multi(0)disk(0)rdisk(%u)", Idx);
    D->Signature = Sector[110]; D->CheckSum = (UINT32)(0 - Sum); D->ArcName = Name; D->ValidPartitionTable = (((UINT8 *)Sector)[510] == 0x55 && ((UINT8 *)Sector)[511] == 0xAA);
    /* GPT: the kernel finds the boot disk by the disk GUID of the header in block 1 */
    if (!EFI_ERROR (Bio->ReadBlocks (Bio, Bio->Media->MediaId, 1, 512, Sector)) && CompareMem (Sector, "EFI PART", 8) == 0) {
      D->IsGpt = 1; CopyMem (D->GptSignature, (UINT8 *)Sector + 56, 16);
    }
    LeInsertTail (Head, &D->ListEntry);
    Print (L"  rdisk(%u): %lu blocks x %u  %s mbr-sig=0x%08x%s\n", Idx, Bio->Media->LastBlock + 1,
           Bio->Media->BlockSize, D->IsGpt ? L"GPT" : L"MBR", D->Signature, Bio->Media->RemovableMedia ? L" (removable)" : L"");
    Idx++;
  }
  FreePool (H);
}

/* ---- RAM disk: the disk the loader was started from, for a machine whose USB ports the kernel cannot use yet. virtdisk.sys reads and writes it ---- */
#define RAMDISK_PIECES 32
typedef struct { UINT32 Sectors, Pieces; struct { UINT32 Base, Sectors; } Piece[RAMDISK_PIECES]; } RAMDISK;
STATIC RAMDISK gRamDisk;
STATIC VOID *RamDiskCopy (VOID) { RAMDISK *R = LowPool (sizeof *R); CopyMem (R, &gRamDisk, sizeof *R); return R; }

/* "ramdisk=<hex address>" on the loader's command line: the whole disk is there already (U-Boot got it over USB); it stays where it is */
STATIC UINT32 RamDiskAddress (EFI_LOADED_IMAGE_PROTOCOL *Li)
{
  CHAR16 *O = Li->LoadOptions; UINTN N = Li->LoadOptionsSize / 2;
  if (O == NULL) return 0;
  for (UINTN i = 0; i + 8 < N; i++)
    if (CompareMem (O + i, L"ramdisk=", 16) == 0) {
      UINT32 V = 0;
      for (i += 8; i < N; i++) {
        CHAR16 C = O[i];
        if (C >= '0' && C <= '9') V = V << 4 | (C - '0'); else if (C >= 'a' && C <= 'f') V = V << 4 | (C - 'a' + 10); else break;
      }
      return V;
    }
  return 0;
}

STATIC EFI_STATUS UseRamDisk (UINT32 At)
{
  UINT32 *Header = (UINT32 *)(UINTN)(At + 512); EFI_PHYSICAL_ADDRESS A = At;
  if ((At & 0xFFF) != 0 || CompareMem (Header, "EFI PART", 8) != 0) return EFI_NOT_FOUND;
  UINT64 Backup = *(UINT64 *)&Header[8];
  if (Backup < 64 || Backup >= 0x400000 || At + ((Backup + 1) << 9) > 0xFFD00000u) return EFI_BAD_BUFFER_SIZE;
  UINTN Pages = (UINTN)(Backup + 8) >> 3;                    /* and 2 MB behind it: the HAL's log, which can be read after a reset; whatever the one who loaded the disk
                                                                put there for the HAL (a U-Boot to go back to), and at the end the USB debugger's buffers */
  EFI_STATUS S = gBS->AllocatePages (AllocateAddress, EfiACPIMemoryNVS, Pages + 512, &A); if (EFI_ERROR (S)) return S;
  SetMem ((UINT8 *)(UINTN)At + Pages * 4096, 0x100000, 0); *(UINT32 *)(UINTN)(At + Pages * 4096) = 0x474F4C58;       /* 'XLOG' */
  gBS->SetWatchdogTimer (0, 0, 0, NULL);
  gRamDisk.Pieces = 1; gRamDisk.Piece[0].Base = At; gRamDisk.Piece[0].Sectors = gRamDisk.Sectors = (UINT32)Backup + 1;
  Print (L"disk in memory at 0x%08x: %u MB\n", At, gRamDisk.Sectors >> 11);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS LoadRamDisk (EFI_HANDLE Partition)
{
  EFI_HANDLE *H, Disk = NULL; UINTN N = 0, Best = 0; EFI_BLOCK_IO_PROTOCOL *Bio = NULL; EFI_DEVICE_PATH_PROTOCOL *Pp, *Dp; EFI_STATUS S;
  UINT32 Sector[128], Sectors = 0;
  /* the whole disk of the boot partition: the longest device path that is the beginning of the partition's */
  S = gBS->HandleProtocol (Partition, &gEfiDevicePathProtocolGuid, (VOID **)&Pp); if (EFI_ERROR (S)) return S;
  S = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &N, &H); if (EFI_ERROR (S)) return S;
  for (UINTN i = 0; i < N; i++) {
    EFI_BLOCK_IO_PROTOCOL *B;
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiBlockIoProtocolGuid, (VOID **)&B)) || B->Media->LogicalPartition || !B->Media->MediaPresent) continue;
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiDevicePathProtocolGuid, (VOID **)&Dp))) continue;
    UINTN L = GetDevicePathSize (Dp) - END_DEVICE_PATH_LENGTH;
    if (L <= Best || L >= GetDevicePathSize (Pp) || CompareMem (Dp, Pp, L) != 0) continue;
    Best = L; Disk = H[i]; Bio = B;
  }
  if (Disk == NULL) return EFI_NOT_FOUND;
  if (Bio->Media->BlockSize != 512) return EFI_UNSUPPORTED;
  /* as much of it as its GPT says is in use: the stick is larger than the image that was written to it */
  S = Bio->ReadBlocks (Bio, Bio->Media->MediaId, 1, 512, Sector); if (EFI_ERROR (S)) return S;
  if (CompareMem (Sector, "EFI PART", 8) != 0) return EFI_UNSUPPORTED;
  UINT64 Backup = *(UINT64 *)&Sector[8];                      /* the header's AlternateLBA: the last sector of the image */
  if (Backup < 64 || Backup > Bio->Media->LastBlock || Backup >= 0x400000) { Print (L"  disk is too large for memory (%lu sectors)\n", Backup); return EFI_BAD_BUFFER_SIZE; }
  Sectors = (UINT32)Backup + 1;
  Print (L"loading the disk into memory: %u MB\n", Sectors >> 11);
  gBS->SetWatchdogTimer (0, 0, 0, NULL);                      /* the firmware resets after 5 minutes otherwise; a USB stick may need longer */
  /* what is free above the window first, in pieces: the kernel needs low pages of the window itself for the images */
  UINT32 Left = Sectors, Lba = 0, Try = (Sectors + 7) >> 3;    /* pages */
  while (Left != 0) {
    EFI_PHYSICAL_ADDRESS A = 0xFFFFFFFFu; UINT32 Need = (Left + 7) >> 3;
    if (gRamDisk.Pieces == RAMDISK_PIECES) return EFI_OUT_OF_RESOURCES;
    if (Try > Need) Try = Need;
    while (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiACPIMemoryNVS, Try, &A)) || (gBias && A < HIGH_RAM)) {
      if (gBias && A < HIGH_RAM) gBS->FreePages (A, Try);
      A = 0xFFFFFFFFu; Try /= 2; if (Try < 256) return EFI_OUT_OF_RESOURCES;
    }
    UINT32 Got = Try * 8 < Left ? Try * 8 : Left;
    gRamDisk.Piece[gRamDisk.Pieces].Base = (UINT32)A; gRamDisk.Piece[gRamDisk.Pieces++].Sectors = Got;
    for (UINT32 Done = 0; Done < Got;) {
      UINT32 Now = Got - Done < 2048 ? Got - Done : 2048;
      S = Bio->ReadBlocks (Bio, Bio->Media->MediaId, Lba + Done, Now * 512, (UINT8 *)(UINTN)A + Done * 512); if (EFI_ERROR (S)) return S;
      Done += Now;
      if (((Lba + Done) & 0x1FFFF) < Now) Print (L"  %u MB\n", (Lba + Done) >> 11);
    }
    Lba += Got; Left -= Got;
  }
  gRamDisk.Sectors = Sectors;
  Print (L"  %u pieces, first at 0x%08x\n", gRamDisk.Pieces, gRamDisk.Piece[0].Base);
  return EFI_SUCCESS;
}

STATIC VOID AddRamDisk (LE *Head)
{
  UINT32 *Sector = (UINT32 *)(UINTN)gRamDisk.Piece[0].Base, Sum = 0; NT_ARC_DISK *D = AllocateZeroPool (sizeof *D);
  for (UINTN k = 0; k < 128; k++) Sum += Sector[k];
  D->Signature = Sector[110]; D->CheckSum = 0 - Sum; D->ArcName = AllocateZeroPool (64); AsciiSPrint (D->ArcName, 64, "multi(0)disk(0)rdisk(0)"); D->ValidPartitionTable = 1;
  D->IsGpt = 1; CopyMem (D->GptSignature, (UINT8 *)Sector + 512 + 56, 16);
  LeInit (Head); LeInsertTail (Head, &D->ListEntry);
  Print (L"  rdisk(0): %u blocks in memory\n", gRamDisk.Sectors);
}

/* ---- boot video (replaces INT 10h) ---- */
STATIC VOID InitBootVideo (NT_BOOTVID_EXT *E)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *G;
  SetMem (E, sizeof *E, 0);
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&G))) { Print (L"  no GOP\n"); return; }
  E->FbBase = (UINT32)G->Mode->FrameBufferBase;
  E->Width = G->Mode->Info->HorizontalResolution; E->Height = G->Mode->Info->VerticalResolution;
  E->Stride = G->Mode->Info->PixelsPerScanLine * 4;
  Print (L"  GOP fb=0x%08x %ux%u stride=%u\n", E->FbBase, E->Width, E->Height, E->Stride);
}

/* ---- PE loader (lib/peldr.c: BlLoadImageEx + relocations) ---- */
#define IMM16(a,b) ((((a)&0xF)<<12) | ((((a)>>10)&1)<<11) | ((((b)>>12)&7)<<8) | ((b)&0xFF))
#define PUT(w0,w1,v) do { (w0) = (UINT16)(((w0) & 0xFBF0) | (((v)>>12)&0xF) | ((((v)>>11)&1)<<10)); \
                          (w1) = (UINT16)(((w1) & 0x8F00) | ((((v)>>8)&7)<<12) | ((v)&0xFF)); } while (0)

#define MAX_MAPS 192
STATIC struct { UINT32 Va, Pa, Pages; } gMaps[MAX_MAPS];
STATIC UINTN gMapCount;

STATIC BOOLEAN VaFree (UINT32 Va, UINT32 Pages)
{
  if (Va < 0x80000000) return FALSE;                       /* kernel space only */
  for (UINTN i = 0; i < gMapCount; i++)
    if (Va < gMaps[i].Va + gMaps[i].Pages * 4096 && gMaps[i].Va < Va + Pages * 4096) return FALSE;
  return TRUE;
}

STATIC EFI_STATUS LoadPe (VOID *File, UINTN FileSize, NT_LDR_ENTRY *Out)
{
  EFI_IMAGE_DOS_HEADER *Dos = File;
  if (FileSize < sizeof *Dos || Dos->e_magic != EFI_IMAGE_DOS_SIGNATURE) return EFI_LOAD_ERROR;
  EFI_IMAGE_NT_HEADERS32 *Nt = (VOID *)((UINT8 *)File + Dos->e_lfanew);
  if (Nt->Signature != EFI_IMAGE_NT_SIGNATURE) return EFI_LOAD_ERROR;
  if (Nt->FileHeader.Machine != 0x01C4) { Print (L"  machine 0x%x is not ARMNT\n", Nt->FileHeader.Machine); return EFI_UNSUPPORTED; }
  if (gMapCount >= MAX_MAPS) return EFI_OUT_OF_RESOURCES;
  UINT32 Size = Nt->OptionalHeader.SizeOfImage, Pref = Nt->OptionalHeader.ImageBase;
  UINTN Pages = EFI_SIZE_TO_PAGES (Size);
  EFI_PHYSICAL_ADDRESS Base;                               /* the image is mapped at its virtual base */
  EFI_STATUS S = LowAllocate (EfiLoaderCode, Pages, &Base);
  if (EFI_ERROR (S)) return S;
  UINT32 Va = Pref;
  if (!VaFree (Va, (UINT32)Pages)) {                       /* drivers have no address of their own: the first gap above the HAL; boot images live below 0x80800000 */
    for (Va = 0x80410000; Va + Pages * 4096 <= 0x80800000 && !VaFree (Va, (UINT32)Pages + 1); Va += 4096) ;
    if (Va + Pages * 4096 > 0x80800000) { Print (L"  no address space for %u pages\n", (UINT32)Pages); return EFI_OUT_OF_RESOURCES; }
  }
  UINT8 *Img = (UINT8 *)(UINTN)Base;
  SetMem (Img, Pages * 4096, 0);
  CopyMem (Img, File, Nt->OptionalHeader.SizeOfHeaders);
  EFI_IMAGE_SECTION_HEADER *Sec = (VOID *)((UINT8 *)&Nt->OptionalHeader + Nt->FileHeader.SizeOfOptionalHeader);
  for (UINTN i = 0; i < Nt->FileHeader.NumberOfSections; i++)
    CopyMem (Img + Sec[i].VirtualAddress, (UINT8 *)File + Sec[i].PointerToRawData,
             Sec[i].SizeOfRawData < Sec[i].Misc.VirtualSize ? Sec[i].SizeOfRawData : Sec[i].Misc.VirtualSize);

  INT32 Delta = (INT32)(Va - Pref);
  UINTN Applied = 0;
  if (Delta != 0) {
    EFI_IMAGE_DATA_DIRECTORY *Rd = &Nt->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_BASERELOC];
    if (Rd->Size == 0) { Print (L"  image needs relocation but has none\n"); return EFI_LOAD_ERROR; }
    UINT8 *P = Img + Rd->VirtualAddress, *End = P + Rd->Size;
    while (P < End) {
      EFI_IMAGE_BASE_RELOCATION *B = (VOID *)P; UINT16 *E = (UINT16 *)(B + 1);
      UINTN Cnt = (B->SizeOfBlock - sizeof *B) / 2;
      for (UINTN k = 0; k < Cnt; k++) {
        UINT16 Type = E[k] >> 12, Off = E[k] & 0xFFF; UINT8 *T = Img + B->VirtualAddress + Off;
        if (Type == 3) { *(UINT32 *)T += Delta; Applied++; }                       /* HIGHLOW */
        else if (Type == 7) {                                                        /* ARM Thumb MOV32 (movw/movt pair) */
          UINT16 *I = (UINT16 *)T;
          UINT32 V = IMM16 (I[0], I[1]) | ((UINT32)IMM16 (I[2], I[3]) << 16);
          V += Delta;
          UINT32 Lo = V & 0xFFFF, Hi = V >> 16;
          PUT (I[0], I[1], Lo); PUT (I[2], I[3], Hi); Applied++;
        }
      }
      P += B->SizeOfBlock;
    }
  }
  gMaps[gMapCount].Va = Va; gMaps[gMapCount].Pa = (UINT32)Base; gMaps[gMapCount].Pages = (UINT32)Pages; gMapCount++;
  Print (L"  VA 0x%08x -> PA 0x%08x (%u pages)%s, entry=0x%08x\n", Va, (UINT32)Base, (UINT32)Pages,
         Delta ? L" relocated" : L" at preferred base", Va + Nt->OptionalHeader.AddressOfEntryPoint);
  Out->DllBase = Va; Out->PhysBase = (UINT32)Base; Out->SizeOfImage = Size;
  Out->EntryPoint = Va + Nt->OptionalHeader.AddressOfEntryPoint;
  return EFI_SUCCESS;
}


/* ---- loaded-module table + string helpers ---- */
#define MAX_MODS 128
STATIC struct { NT_LDR_ENTRY *E; CHAR8 Name[48]; } gMods[MAX_MODS];
STATIC UINTN gModCount;

STATIC NT_USTR MakeUstr (CONST CHAR16 *S)
{
  NT_USTR U; UINTN L = StrLen (S); CHAR16 *B = AllocateZeroPool ((L + 1) * 2); CopyMem (B, S, L * 2);
  U.Length = (UINT16)(L * 2); U.MaximumLength = (UINT16)(L * 2 + 2); U.Buffer = (UINT32)(UINTN)B; return U;
}
STATIC VOID ToAscii (CONST CHAR16 *S, CHAR8 *D, UINTN Max) { UINTN i = 0; for (; S[i] && i + 1 < Max; i++) D[i] = (CHAR8)S[i]; D[i] = 0; }
STATIC CONST CHAR16 *BaseName (CONST CHAR16 *P) { CONST CHAR16 *B = P; for (; *P; P++) if (*P == L'\\') B = P + 1; return B; }

typedef struct { UINT32 OrigFirstThunk, TimeDateStamp, ForwarderChain, Name, FirstThunk; } PE_IMPDESC;
typedef struct { UINT32 Characteristics, TimeDateStamp; UINT16 Major, Minor; UINT32 Name, Base, NumFuncs, NumNames, AddrFuncs, AddrNames, AddrOrds; } PE_EXPDIR;

STATIC UINT32 FindExport (NT_LDR_ENTRY *M, CONST CHAR8 *Name, UINT32 Ordinal)
{
  UINT8 *B = (UINT8 *)(UINTN)M->PhysBase;
  EFI_IMAGE_DOS_HEADER *D = (VOID *)B; EFI_IMAGE_NT_HEADERS32 *N = (VOID *)(B + D->e_lfanew);
  EFI_IMAGE_DATA_DIRECTORY *Dd = &N->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (Dd->Size == 0) return 0;
  PE_EXPDIR *X = (VOID *)(B + Dd->VirtualAddress);
  UINT32 *F = (VOID *)(B + X->AddrFuncs), *Nm = (VOID *)(B + X->AddrNames); UINT16 *O = (VOID *)(B + X->AddrOrds);
  if (Name == NULL) return (Ordinal - X->Base < X->NumFuncs) ? M->DllBase + F[Ordinal - X->Base] : 0;
  for (UINT32 i = 0; i < X->NumNames; i++)
    if (AsciiStrCmp ((CHAR8 *)(B + Nm[i]), Name) == 0) return M->DllBase + F[O[i]];
  return 0;
}

/* a driver that is only a library for others (battc.sys ...): BlLoadImageEx for an import that is not loaded yet. The kernel calls its DllInitialize */
STATIC LE *gLoadOrder; STATIC CHAR16 gDrvDir[192];
STATIC NT_LDR_ENTRY *LoadDependency (CONST CHAR8 *Dll)
{
  CHAR16 Path[260]; VOID *Buf; UINTN Size; NT_LDR_ENTRY *E;
  if (gModCount == MAX_MODS) return NULL;
  UnicodeSPrint (Path, sizeof Path, L"%s\\%a", gDrvDir, Dll);
  if (EFI_ERROR (ReadFile (Path, &Buf, &Size))) return NULL;
  Print (L"  %s (library)\n", Path);
  E = AllocateZeroPool (sizeof *E);
  if (EFI_ERROR (LoadPe (Buf, Size, E))) return NULL;
  E->FullDllName = MakeUstr (Path); E->BaseDllName = MakeUstr (BaseName (Path)); E->Flags |= 0x00800000;   /* LDRP_DRIVER_DEPENDENT_DLL */
  ToAscii (BaseName (Path), gMods[gModCount].Name, 48); gMods[gModCount++].E = E;
  LeInsertTail (gLoadOrder, &E->InLoadOrderLinks);
  return E;
}

/* BlScanImportDescriptorTable equivalent: bind every import thunk to an export of an already loaded module */
STATIC UINTN ResolveImports (NT_LDR_ENTRY *M, CONST CHAR8 *Who)
{
  UINT8 *B = (UINT8 *)(UINTN)M->PhysBase; UINTN Missing = 0, Bound = 0;
  EFI_IMAGE_DOS_HEADER *D = (VOID *)B; EFI_IMAGE_NT_HEADERS32 *N = (VOID *)(B + D->e_lfanew);
  EFI_IMAGE_DATA_DIRECTORY *Dd = &N->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (Dd->Size == 0) return 0;
  for (PE_IMPDESC *I = (VOID *)(B + Dd->VirtualAddress); I->Name; I++) {
    CHAR8 *Dll = (CHAR8 *)(B + I->Name); NT_LDR_ENTRY *Src = NULL;
    for (UINTN k = 0; k < gModCount; k++) if (AsciiStriCmp (gMods[k].Name, Dll) == 0) Src = gMods[k].E;
    if (!Src) Src = LoadDependency (Dll);
    UINT32 *T = (VOID *)(B + (I->OrigFirstThunk ? I->OrigFirstThunk : I->FirstThunk)), *Iat = (VOID *)(B + I->FirstThunk);
    for (; *T; T++, Iat++) {
      UINT32 A = 0;
      if (Src) A = (*T & 0x80000000) ? FindExport (Src, NULL, *T & 0xFFFF) : FindExport (Src, (CHAR8 *)(B + (*T & 0x7FFFFFFF) + 2), 0);
      if (A) { *Iat = A; Bound++; } else { Missing++; Print (L"    %a: unresolved import from %a\n", Who, Dll); }
    }
  }
  Print (L"  %a: %u imports bound, %u missing\n", Who, Bound, Missing);
  return Missing;
}

/* enumerate *.sys in a directory (boot-start driver discovery; hive-driven list comes later) */
STATIC UINTN ListDir (CHAR16 *Dir, CHAR16 Names[][64], UINTN Max)
{
  EFI_FILE_PROTOCOL *F; UINTN n = 0; UINT8 Info[512];
  if (EFI_ERROR (gRoot->Open (gRoot, &F, Dir, EFI_FILE_MODE_READ, 0))) return 0;
  for (;;) {
    UINTN Sz = sizeof Info;
    if (EFI_ERROR (F->Read (F, &Sz, Info)) || Sz == 0) break;
    EFI_FILE_INFO *I = (VOID *)Info; UINTN L = StrLen (I->FileName);
    if (I->Attribute & EFI_FILE_DIRECTORY) continue;
    if (L > 4 && StrCmp (I->FileName + L - 4, L".SYS") == 0 && L < 63 && n < Max) { StrCpyS (Names[n], 64, I->FileName); n++; }
  }
  F->Close (F);
  return n;
}

/* BOOT.INI: first [operating systems] line -> ARC device, NT path, options */
STATIC CHAR8 *Dup2 (CONST CHAR8 *S, UINTN L) { CHAR8 *R = AllocateZeroPool (L + 1); CopyMem (R, S, L); return R; }

STATIC VOID ParseBootIni (CHAR8 **Dev, CHAR8 **Path, CHAR8 **Opts, CHAR8 **Title)
{
  VOID *Buf; UINTN Size;
  *Dev = "multi(0)disk(0)rdisk(0)partition(1)"; *Path = "\\WINDOWS"; *Opts = "/FASTDETECT"; *Title = "Windows (default)";
  if (EFI_ERROR (ReadFile (L"\\BOOT.INI", &Buf, &Size))) { Print (L"  no BOOT.INI, using defaults\n"); return; }
  CHAR8 *T = AllocateZeroPool (Size + 1); CopyMem (T, Buf, Size);
  CHAR8 *P = AsciiStrStr (T, "[operating systems]"); if (P == NULL) return;
  P += 19; while (*P == '\r' || *P == '\n') P++;
  CHAR8 *Eol = P; while (*Eol && *Eol != '\r' && *Eol != '\n') Eol++; *Eol = 0;
  CHAR8 *Bs = AsciiStrStr (P, "\\"); CHAR8 *Eq = AsciiStrStr (P, "=\"");
  if (Bs == NULL || Eq == NULL) return;
  *Dev = Dup2 (P, Bs - P); *Path = Dup2 (Bs, Eq - Bs);
  CHAR8 *Q1 = Eq + 2, *Q2 = Q1; while (*Q2 && *Q2 != '"') Q2++;
  *Title = Dup2 (Q1, Q2 - Q1); if (*Q2) { Q2++; while (*Q2 == ' ') Q2++; *Opts = Dup2 (Q2, AsciiStrLen (Q2)); }
}


/* ---- boot-start driver list from the SYSTEM hive (BlLoadBootDrivers input) ---- */
typedef struct { CHAR8 Name[64]; CHAR8 Image[192]; UINT32 Group, Tag; } BOOT_SVC;

STATIC UINTN HiveBootDrivers (VOID *Buf, UINTN Size, BOOT_SVC *Out, UINTN Max)
{
  HIVE H; UINT32 Sel, Cur = 1, T, L; UINT8 *D; CHAR8 Cs[32]; UINTN n = 0;
  if (!HiveOpen (&H, Buf, Size)) return 0;
  Sel = HiveFindKey (&H, H.Root, "Select"); if (Sel) HiveGetDword (&H, Sel, "Current", &Cur);
  AsciiSPrint (Cs, sizeof Cs, "ControlSet%03u", Cur);
  UINT32 Set = HiveFindKey (&H, H.Root, Cs), Svc = Set ? HiveFindKey (&H, Set, "Services") : 0;
  if (!Svc) return 0;
  /* group order: REG_MULTI_SZ list of group names */
  UINT32 Sgo = HiveFindKey (&H, HiveFindKey (&H, Set, "Control"), "ServiceGroupOrder");
  CHAR8 *Groups = NULL; UINTN GroupLen = 0;
  if (Sgo && HiveGetValue (&H, Sgo, "List", &T, &D, &L) && T == REG_MULTI_SZ) {
    Groups = AllocateZeroPool (L / 2 + 2); GroupLen = L / 2;
    for (UINT32 i = 0; i + 1 < L; i += 2) Groups[i / 2] = (CHAR8)D[i];
  }
  UINT32 *Subs = LowPool (4 * 1024); INTN Ns = HiveSubkeys (&H, Svc, Subs, 1024);
  for (INTN i = 0; i < Ns && n < Max; i++) {
    UINT32 Start;
    BOOT_SVC *S = &Out[n]; SetMem (S, sizeof *S, 0);
    HiveKeyName (&H, Subs[i], S->Name, sizeof S->Name);
    if (!HiveGetDword (&H, Subs[i], "Start", &Start)) continue;
    /* the boot volume is FAT in this bring-up, so Fastfat is forced into the boot-start set */
    if (Start != 0 && AsciiStriCmp (S->Name, "Fastfat") != 0) continue;
    if (!HiveGetString (&H, Subs[i], "ImagePath", S->Image, sizeof S->Image) || S->Image[0] == 0)
      AsciiSPrint (S->Image, sizeof S->Image, "System32\\Drivers\\%a.sys", S->Name);
    CHAR8 Grp[64] = ""; HiveGetString (&H, Subs[i], "Group", Grp, sizeof Grp);
    HiveGetDword (&H, Subs[i], "Tag", &S->Tag);
    S->Group = 0xFFFF; UINT32 Idx = 0;
    for (UINTN o = 0; o < GroupLen && Groups[o]; Idx++) { if (AsciiStriCmp (Groups + o, Grp) == 0) { S->Group = Idx; break; } o += AsciiStrLen (Groups + o) + 1; }
    n++;
  }
  for (UINTN a = 1; a < n; a++) {            /* insertion sort: group order, then tag */
    BOOT_SVC Key = Out[a]; UINTN b = a;
    while (b > 0 && (Out[b-1].Group > Key.Group || (Out[b-1].Group == Key.Group && Out[b-1].Tag > Key.Tag))) { Out[b] = Out[b-1]; b--; }
    Out[b] = Key;
  }
  return n;
}


/* ---- ARMv7 short-descriptor page tables: identity map + image VAs (NT kernel space at 0x80000000) ---- */
#define L1_SECT_NORMAL ((1u<<12)|(3u<<10)|(1u<<3)|(1u<<2)|2u)
#define L1_SECT_DEV    ((3u<<10)|(1u<<2)|2u)
#define L2_PAGE_NORMAL ((1u<<6)|(3u<<4)|(1u<<3)|(1u<<2)|2u)
STATIC UINT32 *gL1;
STATIC NT_BOOTVID_EXT *gBootVid;

/*
 * NT-style layout on ARMv7: the "PDE page" (1024 entries, one per 4 MB) lives at 0xC0300000 and doubles as the
 * hardware L2 table that maps the PTE area at 0xC0000000. Every PTE page is 4 consecutive 1 KB hardware L2 tables,
 * so each NT PDE is mirrored by 4 L1 descriptors. 0..2 GB stay identity-mapped with sections for the boot phase.
 */
STATIC UINT32 *gPde;
STATIC EFI_STATUS NewPage (UINT32 **Out)
{
  EFI_PHYSICAL_ADDRESS T;
  if (EFI_ERROR (LowAllocate (EfiRuntimeServicesData, 1, &T))) return EFI_OUT_OF_RESOURCES;
  SetMem ((VOID *)(UINTN)T, 4096, 0); *Out = (UINT32 *)(UINTN)T; return EFI_SUCCESS;
}
STATIC UINT32 gMapAttr = L2_PAGE_NORMAL;

/* ---- machines: QEMU virt (Cortex-A15) and the HTC HD2 (QSD8250, Scorpion) ---- */
STATIC BOOLEAN IsQsd8250 (VOID)
{
  UINT32 Midr;
  __asm__ volatile ("mrc p15,0,%0,c0,c0,0" : "=r"(Midr));
  return (Midr & 0xFF00FFF0u) == 0x510000F0u;       /* Qualcomm, part 0x00F */
}

STATIC BOOLEAN IsExynos5420 (VOID)                          /* Galaxy Note Pro 12.2: Cortex-A15 r2p3, QEMU's is an r2p1 */
{
  UINT32 Midr;
  __asm__ volatile ("mrc p15,0,%0,c0,c0,0" : "=r"(Midr));
  return Midr == 0x412FC0F3u;
}
STATIC BOOLEAN IsSurfaceRt (VOID) { return AsciiStrCmp (gBoard, "microsoft,surface-rt") == 0; }      /* Tegra 3. Not by the processor: others have a Cortex-A9 too */
STATIC BOOLEAN IsVirt (VOID) { return !IsQsd8250 () && !IsExynos5420 () && !IsSurfaceRt (); }

#define L1_SECT_ALIAS ((1u<<12)|(3u<<10)|(1u<<3)|(1u<<2)|2u)
/* The window of a machine with high RAM only, in the firmware's page table: nothing of a Tegra 3 is at these addresses, nor of QEMU's virt with
 * the PCI window left alone (HIGHRAM below). Domain and security bit are those the firmware uses for the RAM itself. */
STATIC EFI_STATUS MapWindow (VOID)
{
  UINT32 Ttbcr, Ttbr, Pat, *L1;
  __asm__ volatile ("mrc p15,0,%0,c2,c0,2\n mrc p15,0,%1,c2,c0,0" : "=r"(Ttbcr), "=r"(Ttbr));
  if (Ttbcr & 0x80000007u) { Print (L"page table format of the firmware not supported (TTBCR 0x%x)\n", Ttbcr); return EFI_UNSUPPORTED; }
  L1 = (UINT32 *)(UINTN)(Ttbr & ~0x3FFFu);
  for (UINT32 i = 0; i < HIGH_SIZE >> 20; i++) {
    Pat = L1[(HIGH_RAM >> 20) + i];
    if ((Pat & 3) == 0) continue;                            /* no RAM */
    Pat = (Pat & 3) == 1 ? (Pat & 0x1E0) | ((Pat & 8) << 16) : Pat & 0x801E0;
    L1[(HIGH_VA >> 20) + i] = (HIGH_RAM + (i << 20)) | Pat | L1_SECT_ALIAS;
    __asm__ volatile ("mcr p15,0,%0,c7,c10,1" :: "r"(&L1[(HIGH_VA >> 20) + i]) : "memory");
  }
  __asm__ volatile ("dsb sy\n mcr p15,0,%0,c8,c7,0\n dsb sy\n isb" :: "r"(0) : "memory");
  gBias = HIGH_RAM - HIGH_VA;
  return EFI_SUCCESS;
}

/* What the kernel and the HAL may use of a descriptor as ordinary memory */
STATIC BOOLEAN IsRam (EFI_MEMORY_DESCRIPTOR *E)
{
  if (E->Type == EfiMemoryMappedIO || E->Type == EfiMemoryMappedIOPortSpace) return FALSE;
  if (!IsVirt ()) return E->Type != EfiReservedMemoryType;     /* modem, shared memory, log rings: uncached mappings only */
  return E->PhysicalStart >= 0x40000000ull;
}
STATIC EFI_STATUS MapOne (UINT32 Va, UINT32 Pa)
{
  UINT32 r = Va >> 22, *T;
  if (!(gPde[r] & 2)) {
    if (EFI_ERROR (NewPage (&T))) return EFI_OUT_OF_RESOURCES;
    gPde[r] = (UINT32)(UINTN)T | L2_PAGE_NORMAL;
    for (UINT32 q = 0; q < 4; q++) gL1[r * 4 + q] = ((UINT32)(UINTN)T + q * 0x400) | 1;
  }
  T = (UINT32 *)(UINTN)(gPde[r] & ~0xFFFu);
  T[(Va >> 12) & 0x3FF] = (Pa & ~0xFFFu) | gMapAttr;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS BuildPageTables (VOID)
{
  EFI_PHYSICAL_ADDRESS A;
  if (EFI_ERROR (LowAllocate (EfiRuntimeServicesData, 8, &A))) return EFI_OUT_OF_RESOURCES;
  UINT32 P = ((UINT32)A + 0x3FFF) & ~0x3FFFu;                 /* L1 is 16 KB, 16 KB aligned */
  gL1 = (UINT32 *)(UINTN)P; SetMem (gL1, 0x4000, 0);
  /* devices: only GIC/UART/RTC/virtio (0x08000000..0x0BFFFFFF). Everything below stays unmapped so that NULL
     dereferences fault instead of hitting the flash (a stray store there erased the firmware). */
  if (IsVirt ()) for (UINT32 i = 0x080; i < 0x0C0; i++) gL1[i] = (i << 20) | L1_SECT_DEV;
  {
    /* identity-map only the RAM that actually exists, so the rest of 1..2 GB (user VAs such as 0x7C900000 and
       0x7FFE0000) is free for the system process */
    UINTN Sz = 0, Key, Ds; UINT32 Ver;
    gBS->GetMemoryMap (&Sz, NULL, &Key, &Ds, &Ver);
    Sz += 8 * Ds;
    EFI_MEMORY_DESCRIPTOR *M = LowPool (Sz);
    if (M && !EFI_ERROR (gBS->GetMemoryMap (&Sz, M, &Key, &Ds, &Ver))) {
      for (UINT8 *P = (UINT8 *)M; P < (UINT8 *)M + Sz; P += Ds) {
        EFI_MEMORY_DESCRIPTOR *E = (EFI_MEMORY_DESCRIPTOR *)P;
        UINT64 End = E->PhysicalStart + E->NumberOfPages * 4096;
        if (!IsRam (E)) continue;
        if (E->PhysicalStart >= PhysLimit () || (gBias && E->PhysicalStart < HIGH_RAM)) continue;
        if (End > PhysLimit ()) End = PhysLimit ();
        for (UINT32 i = (UINT32)(E->PhysicalStart >> 20); i < (UINT32)((End + 0xFFFFF) >> 20); i++) gL1[i - (gBias >> 20)] = (i << 20) | L1_SECT_NORMAL;
      }
    }
    if (M) FreePool (M);
  }
  if (EFI_ERROR (NewPage (&gPde))) return EFI_OUT_OF_RESOURCES;
  for (UINTN m = 0; m < gMapCount; m++)
    for (UINT32 pg = 0; pg < gMaps[m].Pages; pg++)
      if (EFI_ERROR (MapOne (gMaps[m].Va + pg * 4096, gMaps[m].Pa + pg * 4096))) return EFI_OUT_OF_RESOURCES;
  {
    UINT32 *U;                                                /* KI_USER_SHARED_DATA at 0xFFFF9000 */
    if (EFI_ERROR (NewPage (&U))) return EFI_OUT_OF_RESOURCES;
    if (EFI_ERROR (MapOne (0xFFFF9000u, (UINT32)(UINTN)U))) return EFI_OUT_OF_RESOURCES;
  }
  {
    /* HAL device window (HAL_VA_START 0xFFC00000): GICD, GICC, PL011, PL031 at fixed kernel VAs so that they stay
       reachable from every process (the identity map only exists in the boot/system L1). The other HALs map their own. */
    static const UINT32 Dev[4] = { 0x08000000u, 0x08010000u, 0x09000000u, 0x09010000u };
    gMapAttr = (3u << 4) | (1u << 2) | 2u | 1u;
    for (UINT32 i = 0; i < 4 && IsVirt (); i++) if (EFI_ERROR (MapOne (0xFFC00000u + i * 0x1000, Dev[i]))) return EFI_OUT_OF_RESOURCES;
    gMapAttr = L2_PAGE_NORMAL;
  }
  /* self map: PDE page is the PTE page of the PTE area (region 0x300) */
  gPde[0x300] = (UINT32)(UINTN)gPde | L2_PAGE_NORMAL;
  for (UINT32 q = 0; q < 4; q++) gL1[0x300 * 4 + q] = ((UINT32)(UINTN)gPde + q * 0x400) | 1;
  return EFI_SUCCESS;
}

/* Clean and invalidate the data caches by set and way, all levels up to the point of coherency */
STATIC VOID FlushDataCaches (VOID)
{
  UINT32 Clidr, Ccsidr;
  __asm__ volatile ("dmb sy\n mrc p15,1,%0,c0,c0,1" : "=r"(Clidr) :: "memory");
  for (UINT32 l = 0; l < ((Clidr >> 24) & 7); l++) {
    if (((Clidr >> (l * 3)) & 7) < 2) continue;                /* no data cache at this level */
    __asm__ volatile ("mcr p15,2,%1,c0,c0,0\n isb\n mrc p15,1,%0,c0,c0,0" : "=r"(Ccsidr) : "r"(l << 1));
    UINT32 Line = (Ccsidr & 7) + 4, Ways = (Ccsidr >> 3) & 0x3FF, Sets = (Ccsidr >> 13) & 0x7FFF;
    UINT32 WayShift = Ways ? (UINT32)__builtin_clz (Ways) : 0;
    for (UINT32 w = 0; w <= Ways; w++)
      for (UINT32 st = 0; st <= Sets; st++)
        __asm__ volatile ("mcr p15,0,%0,c7,c14,2" :: "r"((w << WayShift) | (st << Line) | (l << 1)) : "memory");   /* DCCISW */
  }
  __asm__ volatile ("mcr p15,2,%0,c0,c0,0\n dsb sy\n isb" :: "r"(0) : "memory");
  if (IsSurfaceRt () && (*(volatile UINT32 *)0x50043100u & 1)) { /* the L2 cache is not the processor's: PL310, if the firmware uses it */
    *(volatile UINT32 *)0x500437FCu = 0xFF;                    /* clean and invalidate all 8 ways */
    __asm__ volatile ("dsb sy" ::: "memory");
    while (*(volatile UINT32 *)0x500437FCu & 0xFF) { }
    *(volatile UINT32 *)0x50043730u = 0;                       /* drain */
    __asm__ volatile ("dsb sy" ::: "memory");
  }
}

/* Memory types. Mm keeps software bits in TEX, so TEX remap has to be on: C B = 00 strongly ordered, 01 Device, 10 Normal not
 * cached (write combining), 11 Normal cached. Cached means write through on the QSD8250 (the Scorpion's table walker does not see
 * the L1 data cache, and NT does not clean its page tables) and write back elsewhere: the Cortex-A15 does not cache write-through memory at all. */
STATIC VOID SetMemoryTypes (VOID)
{
  UINT32 Sctlr;
  __asm__ volatile ("mcr p15,0,%0,c10,c2,0\n mcr p15,0,%1,c10,c2,1\n isb" :: "r"(0x000BAAA4u), "r"(IsQsd8250 () ? 0x80808080u : 0x40404040u) : "memory");
  __asm__ volatile ("mrc p15,0,%0,c1,c0,0" : "=r"(Sctlr));
  Sctlr = (Sctlr | (1u << 28)) & ~((1u << 29) | (3u << 19) | 2u);  /* TRE on; AFE, WXN/UWXN and alignment checks off */
  __asm__ volatile ("mcr p15,0,%0,c1,c0,0\n isb" :: "r"(Sctlr) : "memory");
}

/* The switch itself runs from a low page: the loader's own code and stack may lie anywhere */
__asm__ (".pushsection .text.switch,\"ax\"\n .arm\n .balign 4\n SwitchCode:\n"      /* r0 TTBR0, r1 entry, r2 loader block, r3 stack */
  " dsb\n mcr p15,0,r0,c2,c0,0\n mov r12,#0\n mcr p15,0,r12,c2,c0,2\n mov r0,#1\n mcr p15,0,r0,c3,c0,0\n mcr p15,0,r12,c13,c0,1\n isb\n"
  " mcr p15,0,r12,c8,c7,0\n mcr p15,0,r12,c7,c5,0\n mcr p15,0,r12,c7,c5,6\n dsb\n isb\n mov sp,r3\n mov r0,r2\n mov lr,#0\n bx r1\n"
  "SwitchEnd:\n .popsection\n");
extern UINT8 SwitchCode[], SwitchEnd[];
STATIC UINT8 *gSwitch;                                       /* one page of code, then the stack */
#define SWITCH_PAGES 9

STATIC VOID InstallPageTables (UINT32 Entry, VOID *Block)
{
  __asm__ volatile ("cpsid if" ::: "memory");
  CopyMem (gSwitch, SwitchCode, SwitchEnd - SwitchCode);
  FlushDataCaches ();
  SetMemoryTypes (); FlushDataCaches ();
  __asm__ volatile ("mcr p15,0,%0,c7,c5,0\n dsb\n isb" :: "r"(0) : "memory");
  ((VOID (*)(UINT32, UINT32, VOID *, VOID *))(UINTN)gSwitch) ((UINT32)(UINTN)gL1 | (IsSurfaceRt () ? 0x48 : 0x4A), Entry, Block, gSwitch + SWITCH_PAGES * 4096);
}

/* ---- memory descriptors (replaces INT 15h/E820) ---- */
STATIC NT_MEM_TYPE MapType (UINT32 T)
{
  switch (T) {
    case EfiConventionalMemory: case EfiBootServicesCode: return LoaderFree;
    case EfiBootServicesData: case EfiLoaderData: return LoaderOsloaderHeap;   /* loader block, hive, strings: kept until MmFreeLoaderBlock */
    case EfiLoaderCode: return LoaderSystemCode;   /* kernel/HAL/driver images and the loader itself: never free */
    case EfiRuntimeServicesData: return LoaderMemoryData;  /* loader page tables: RAM, but never freed */
    case EfiPalCode: return LoaderNlsData;         /* NLS tables (allocated contiguously, see below) */
    case EfiUnusableMemory: return LoaderBad;
    default: return LoaderFirmwarePermanent;
  }
}

/* The screen's memory, when it is RAM: U-Boot counts it as its own boot services memory, which is free once the system runs.
   The display goes on reading it, so it is no memory of the system's. */
STATIC UINT32 gFbPage, gFbEnd;
STATIC VOID FindFrameBuffer (VOID)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *G;
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&G)) || G->Mode->FrameBufferBase == 0) return;
  UINT32 Size = G->Mode->Info->PixelsPerScanLine * 4 * G->Mode->Info->VerticalResolution;
  if (G->Mode->FrameBufferSize > Size) Size = (UINT32)G->Mode->FrameBufferSize;
  gFbPage = (UINT32)(G->Mode->FrameBufferBase >> 12); gFbEnd = (UINT32)((G->Mode->FrameBufferBase + Size + 0xFFF) >> 12);
}

STATIC BOOLEAN AddMemory (LE *Head, NT_MDL *Pool, UINTN PoolMax, UINTN *Used, UINT32 Type, UINT32 Base, UINT32 End)
{
  NT_MDL *Last = *Used ? &Pool[*Used - 1] : NULL;
  if (Base >= End) return TRUE;
  if (Last && Last->MemoryType == Type && Last->BasePage + Last->PageCount == Base) { Last->PageCount += End - Base; return TRUE; }
  if (*Used >= PoolMax) return FALSE;
  NT_MDL *M = &Pool[(*Used)++];
  M->MemoryType = Type; M->BasePage = Base; M->PageCount = End - Base;
  LeInsertTail (Head, &M->ListEntry);
  return TRUE;
}

/* Called right before ExitBootServices: the descriptors are pool-allocated up front so that
 * the memory map is not modified between GetMemoryMap and ExitBootServices. */
STATIC EFI_STATUS BuildMemory (LE *Head, NT_MDL *Pool, UINTN PoolMax, UINTN *MapKey)
{
  UINTN Sz = 0, Key, Ds; UINT32 Ver; EFI_MEMORY_DESCRIPTOR *Map, *D; UINTN n = 0;
  gBS->GetMemoryMap (&Sz, NULL, &Key, &Ds, &Ver);
  Sz += 8 * Ds; Map = LowPages (EFI_SIZE_TO_PAGES (Sz));
  if (Map == NULL) return EFI_OUT_OF_RESOURCES;
  UINTN Got = Sz;
  EFI_STATUS S = gBS->GetMemoryMap (&Got, Map, &Key, &Ds, &Ver);
  if (EFI_ERROR (S)) return S;
  LeInit (Head);
  for (D = Map; (UINT8 *)D < (UINT8 *)Map + Got; D = (VOID *)((UINT8 *)D + Ds)) {
    UINT32 T = MapType (D->Type), B = (UINT32)(D->PhysicalStart >> 12), E = B + (UINT32)D->NumberOfPages;
    if (gBias && D->PhysicalStart < HIGH_RAM) continue;        /* HIGHRAM test: not there */
    UINT32 F = MIN (MAX (gFbPage, B), E), L = MIN (MAX (gFbEnd, F), E);      /* the part of it that is the screen's */
    if (!AddMemory (Head, Pool, PoolMax, &n, T, B, F) || !AddMemory (Head, Pool, PoolMax, &n, LoaderFirmwarePermanent, F, L) ||
        !AddMemory (Head, Pool, PoolMax, &n, T, L, E)) return EFI_BUFFER_TOO_SMALL;
  }
  *MapKey = Key;
  return EFI_SUCCESS;
}

STATIC CHAR8 *Dup (CONST CHAR8 *S) { UINTN L = AsciiStrLen (S) + 1; CHAR8 *R = LowPool (L); CopyMem (R, S, L); return R; }

/* The ESP only carries the EFI boot files and BOOT.INI; the NT system volume is a separate partition.  Find the
 * file system that holds <NtPath>\SYSTEM32\NTOSKRNL.EXE and make it the root for everything that follows. */
STATIC VOID SelectNtVolume (CONST CHAR8 *NtPath)
{
  CHAR16 Probe[160]; EFI_HANDLE *H; UINTN N = 0;
  UnicodeSPrint (Probe, sizeof Probe, L"%a\\SYSTEM32\\NTOSKRNL.EXE", NtPath);
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &N, &H))) return;
  for (UINTN i = 0; i < N; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs; EFI_FILE_PROTOCOL *Root, *F;
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || EFI_ERROR (Fs->OpenVolume (Fs, &Root))) continue;
    if (!EFI_ERROR (Root->Open (Root, &F, Probe, EFI_FILE_MODE_READ, 0))) {
      F->Close (F); gRoot = Root; Print (L"  NT system volume: file system handle %u of %u\n", i, N); FreePool (H); return;
    }
    Root->Close (Root);
  }
  FreePool (H);
  Print (L"  no separate NT volume found, using the boot volume\n");
}

/* The whole screen: firmware may have picked a mode that shows part of the frame buffer only, for the sake of another system
   (Exynos5420Pkg: a phone's portrait mode on the tablet's landscape panel). The full mode is as wide as the buffer's lines. */
STATIC VOID FullScreenMode (VOID)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *G; EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info; UINTN Size;
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&G))) return;
  UINT32 Line = G->Mode->Info->PixelsPerScanLine;
  if (G->Mode->Info->HorizontalResolution >= Line) return;
  for (UINT32 m = 0; m < G->Mode->MaxMode; m++) {
    if (EFI_ERROR (G->QueryMode (G, m, &Size, &Info))) continue;
    BOOLEAN Full = Info->HorizontalResolution == Line; FreePool (Info);
    if (Full) { G->SetMode (G, m); return; }
  }
}

/* ---- quiet display: loader messages go to the serial console only, the screen stays black for the kernel's boot logo ---- */
STATIC VOID QuietDisplay (VOID)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *G; EFI_GRAPHICS_OUTPUT_BLT_PIXEL Black = { 0, 0, 0, 0 };
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *Out; EFI_HANDLE *H; UINTN N, i;
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&G))) return;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleTextOutProtocolGuid, NULL, &N, &H))) return;
  for (i = 0; i < N; i++) {                                /* a text console that is not drawn on a framebuffer = the UART terminal */
    VOID *Any;
    if (!EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiGraphicsOutputProtocolGuid, &Any))) continue;
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiDevicePathProtocolGuid, &Any))) continue;   /* ConOut/StdErr splitters: no device */
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiSimpleTextOutProtocolGuid, (VOID **)&Out)) || Out == gST->ConOut) continue;
    gST->ConOut->EnableCursor (gST->ConOut, FALSE);
    gST->ConOut = Out;
    G->Blt (G, &Black, EfiBltVideoFill, 0, 0, 0, 0, G->Mode->Info->HorizontalResolution, G->Mode->Info->VerticalResolution, 0);
    break;
  }
  FreePool (H);
}

EFI_STATUS EFIAPI UefiMain (EFI_HANDLE Image, EFI_SYSTEM_TABLE *St)
{
  EFI_LOADED_IMAGE_PROTOCOL *Li; EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs; VOID *Buf; UINTN Size; NT_LDR_ENTRY *K;
  FullScreenMode ();
  QuietDisplay ();
  Print (L"NTLDR-ARM (UEFI) - OS loader for ARM32\n");
  if (EFI_ERROR (gBS->HandleProtocol (Image, &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) ||
      EFI_ERROR (gBS->HandleProtocol (Li->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
      EFI_ERROR (Fs->OpenVolume (Fs, &gRoot))) { Print (L"cannot open boot volume\n"); return EFI_LOAD_ERROR; }

  /* Boot debugger hook: if \\DEBUG exists on the boot volume, print our load address and wait
   * until a debugger (QEMU gdbstub: "set var gWaitForDebugger=0") releases us.  gdb loads symbols with
   *   add-symbol-file NtLdrArm.debug -o <ImageBase>                                                  */
  Print (L"loader image base = 0x%08x, size 0x%x\n", (UINT32)(UINTN)Li->ImageBase, (UINT32)Li->ImageSize);
  { EFI_FILE_PROTOCOL *Dbg;
    if (!EFI_ERROR (gRoot->Open (gRoot, &Dbg, L"\\DEBUG", EFI_FILE_MODE_READ, 0))) {
      Dbg->Close (Dbg);
      Print (L"DEBUG file found: waiting for debugger (gWaitForDebugger at 0x%08x)\n", (UINT32)(UINTN)&gWaitForDebugger);
      while (gWaitForDebugger) { __asm__ volatile ("yield"); }
    } }

  FindBoard ();
  UINT32 At;
  { EFI_FILE_PROTOCOL *F;                                    /* \\HIGHRAM, \\RAMDISK on the boot volume: do in QEMU (2 GB of RAM) what a Surface RT needs */
    if (IsSurfaceRt () || !EFI_ERROR (gRoot->Open (gRoot, &F, L"\\HIGHRAM", EFI_FILE_MODE_READ, 0))) {
      EFI_STATUS Ws = MapWindow (); if (EFI_ERROR (Ws)) return Ws;
      Print (L"RAM at 0x%08x is seen at 0x%08x\n", HIGH_RAM, HIGH_VA);
    }
    At = RamDiskAddress (Li);
    if (At != 0 || IsSurfaceRt () || !EFI_ERROR (gRoot->Open (gRoot, &F, L"\\RAMDISK", EFI_FILE_MODE_READ, 0))) {
      EFI_STATUS Rs = At != 0 ? UseRamDisk (At) : LoadRamDisk (Li->DeviceHandle);
      if (EFI_ERROR (Rs)) { Print (L"RAM disk: %r\n", Rs); if (IsSurfaceRt ()) { gBS->Stall (10000000); return Rs; } }
    } }

  NT_LPB *B = AllocateZeroPool (sizeof *B);
  B->Magic = LPB_MAGIC;
  LeInit (&B->LoadOrderListHead); LeInit (&B->BootDriverListHead);

  Print (L"disks:\n");
  LE *Disks = AllocateZeroPool (sizeof (LE)); if (At != 0) AddRamDisk (Disks); else BuildArcDisks (Disks); B->ArcDiskInformation = Disks;

  Print (L"video:\n");
  NT_BOOTVID_EXT *Ext = AllocateZeroPool (sizeof *Ext); InitBootVideo (Ext); gBootVid = Ext;
  {
    /* real LOADER_PARAMETER_EXTENSION (arc.h), 32-bit ARM layout: Size, Profile(16), Major, Minor, ..., FirmwareDescriptorListHead */
    UINT32 *X = AllocateZeroPool (160);
    X[0] = 72; X[5] = 5; X[6] = 2;
    X[19] = 0x46504F47; X[20] = Ext->FbBase; X[21] = Ext->Width; X[22] = Ext->Height; X[23] = Ext->Stride;   /* 'GOPF': UEFI GOP framebuffer for uefifb.sys */
    {
      UINT32 End = 0x80000000u;
      for (UINTN m = 0; m < gMapCount; m++) { UINT32 E = gMaps[m].Va + gMaps[m].Pages * 4096; if (E > End) End = E; }
      if (End < 0x80800000u) End = 0x80800000u;
      End = (End + 0x3FFFFFu) & ~0x3FFFFFu;
      X[10] = (End - 0x80000000u) >> 12;                 /* LoaderPagesSpanned */
    }
    {                                                    /* 'ACPI': the RSDP, for the HAL */
      VOID *Rsdp = NULL;
      if (EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, &Rsdp))) EfiGetSystemConfigurationTable (&gEfiAcpi10TableGuid, &Rsdp);
      if (Rsdp == NULL && IsVirt ()) Rsdp = QemuAcpiTables ();
      if (Rsdp == NULL) Rsdp = BoardAcpiTables ();         /* the firmware has none: ours for this board, if there are any */
      EFI_FILE_PROTOCOL *F;
      if (!EFI_ERROR (gRoot->Open (gRoot, &F, L"\\NOACPI", EFI_FILE_MODE_READ, 0))) Rsdp = NULL;
      if (Rsdp != NULL) { X[24] = 0x49504341; X[25] = (UINT32)(UINTN)Rsdp; }
      Print (L"  ACPI: RSDP at 0x%08x\n", X[25]);
    }
    X[12] = (UINT32)(UINTN)SmbiosHeader ();              /* SMBiosEPSHeader: name of the processor, BIOS version */
    {                                                    /* 'TIME': seconds since 1970, for HALs that cannot reach their clock */
      EFI_TIME T;
      if (!EFI_ERROR (gST->RuntimeServices->GetTime (&T, NULL)) && T.Year >= 1970 && T.Month >= 1) {
        UINT32 Y = T.Year - (T.Month < 3), M = T.Month < 3 ? T.Month + 9 : T.Month - 3;
        UINT32 Days = Y * 365 + Y / 4 - Y / 100 + Y / 400 + (M * 153 + 2) / 5 + T.Day - 1 - 719468;
        X[26] = 0x454D4954; X[27] = ((Days * 24 + T.Hour) * 60 + T.Minute) * 60 + T.Second;
      }
    }
    if (gBias) { X[28] = 0x53414942; X[29] = gBias; }        /* 'BIAS': physical - virtual of what the loader hands over */
    if (gBoardSize) { CHAR8 *Name = LowPool (sizeof gBoard); if (Name) { CopyMem (Name, gBoard, sizeof gBoard); X[32] = 0x44524F42; X[33] = (UINT32)(UINTN)Name; } }     /* 'BORD': name of the board */
    if (gRamDisk.Sectors) { X[30] = 0x4B445352; X[31] = (UINT32)(UINTN)RamDiskCopy (); }     /* 'RSDK' */
    ((LE *)&X[16])->Flink = (LE *)&X[16]; ((LE *)&X[16])->Blink = (LE *)&X[16];
    B->Extension = X;
  }

  Print (L"boot.ini:\n");
  CHAR8 *Dev, *NtPath, *Opts, *Title;
  ParseBootIni (&Dev, &NtPath, &Opts, &Title);
  Print (L"  \"%a\"  device=%a  path=%a  options=%a\n", Title, Dev, NtPath, Opts);
  SelectNtVolume (NtPath);
  CHAR16 Sys32[128]; UnicodeSPrint (Sys32, sizeof Sys32, L"%a\\SYSTEM32", NtPath);
  CHAR16 Tmp[192]; EFI_STATUS S; NT_LDR_ENTRY *E; CHAR8 Who[48];

  /* 1. kernel, 2. HAL, 3. boot-start drivers: load everything first, then bind imports (kernel<->hal are circular in NT) */
  Print (L"images:\n");
  UnicodeSPrint (Tmp, sizeof Tmp, L"%s\\NTOSKRNL.EXE", Sys32);
  CONST CHAR16 *Fixed[2] = { Tmp, NULL };
  CHAR16 HalPath[192]; UnicodeSPrint (HalPath, sizeof HalPath, L"%s\\HAL.DLL", Sys32); Fixed[1] = HalPath;
  for (UINTN i = 0; i < 2; i++) {
    if (i == 1 && !IsVirt ()) {                      /* the machine's HAL, under the name everything imports */
      CHAR16 Own[192]; UnicodeSPrint (Own, sizeof Own, L"%s\\%s", Sys32, IsQsd8250 () ? L"HALQSD.DLL" : IsSurfaceRt () ? L"HALTEG.DLL" : L"HALEXY.DLL");
      Print (L"  %s: %s\n", IsQsd8250 () ? L"Qualcomm QSD8250" : IsSurfaceRt () ? L"Microsoft Surface RT (Tegra 3)" : L"Samsung Exynos 5420", Own);
      S = ReadFile (Own, &Buf, &Size);
    } else S = ReadFile ((CHAR16 *)Fixed[i], &Buf, &Size);
    if (EFI_ERROR (S)) { Print (L"  %s: %r\n", Fixed[i], S); return S; }
    E = AllocateZeroPool (sizeof *E);
    Print (L"  %s\n", Fixed[i]);
    S = LoadPe (Buf, Size, E); if (EFI_ERROR (S)) { Print (L"  load failed: %r\n", S); return S; }
    E->FullDllName = MakeUstr (Fixed[i]); E->BaseDllName = MakeUstr (BaseName (Fixed[i]));
    ToAscii (BaseName (Fixed[i]), gMods[gModCount].Name, 48); gMods[gModCount++].E = E;
    LeInsertTail (&B->LoadOrderListHead, &E->InLoadOrderLinks);
    if (i == 0) {
      /* a clock that lost its battery: it is not earlier than when this kernel was linked (logon stops at an impossible date) */
      UINT32 *X = B->Extension, Built = ((EFI_IMAGE_NT_HEADERS32 *)((UINT8 *)Buf + ((EFI_IMAGE_DOS_HEADER *)Buf)->e_lfanew))->FileHeader.TimeDateStamp;
      Print (L"  clock: %u, kernel built: %u\n", X[26] == 0x454D4954 ? X[27] : 0, Built);
      if (X[26] != 0x454D4954 || X[27] < Built) { X[26] = 0x454D4954; X[27] = Built; }
      K = E;
    }
  }
  /* SYSTEM hive: boot-start drivers come from ControlSet\Services (Start=0) in group order */
  VOID *HiveBuf = NULL; UINTN HiveSize = 0;
  UnicodeSPrint (Tmp, sizeof Tmp, L"%s\\CONFIG\\SYSTEM", Sys32);
  if (EFI_ERROR (ReadFile (Tmp, &HiveBuf, &HiveSize))) HiveBuf = NULL;
  STATIC BOOT_SVC Svcs[64]; UINTN Nsvc = HiveBuf ? HiveBootDrivers (HiveBuf, HiveSize, Svcs, 64) : 0;
  Print (L"boot-start drivers (%a):\n", Nsvc ? "from SYSTEM hive" : "directory scan, no usable hive");
  CHAR16 Names[16][64]; CHAR16 DrvDir[192]; UnicodeSPrint (DrvDir, sizeof DrvDir, L"%s\\DRIVERS", Sys32);
  UINTN Nd = 0;
  if (Nsvc == 0) Nd = ListDir (DrvDir, Names, 16);
  UINTN Total = Nsvc ? Nsvc : Nd;
  for (UINTN i = 0; i < Total; i++) {
    if (Nsvc) {
      CHAR8 *Img = Svcs[i].Image; if (Img[0] == '\\') { CHAR8 *Sl = AsciiStrStr (Img + 1, "\\"); if (Sl) Img = Sl; }
      UnicodeSPrint (Tmp, sizeof Tmp, L"%a\\%a", NtPath, Img);
      for (CHAR16 *c = Tmp; *c; c++) if (*c == L'/') *c = L'\\';
      Print (L"  [%a grp=%u tag=%u] %s ", Svcs[i].Name, Svcs[i].Group == 0xFFFF ? 0 : Svcs[i].Group, Svcs[i].Tag, Tmp);
    } else {
      UnicodeSPrint (Tmp, sizeof Tmp, L"%s\\%s", DrvDir, Names[i]); Print (L"  %s ", Tmp);
    }
    S = ReadFile (Tmp, &Buf, &Size);
    if (EFI_ERROR (S)) { Print (L"- not on disk, skipped\n"); continue; }
    Print (L"\n");
    E = AllocateZeroPool (sizeof *E);
    if (EFI_ERROR (LoadPe (Buf, Size, E))) { Print (L"  skipped (load failed)\n"); continue; }
    E->FullDllName = MakeUstr (Tmp); E->BaseDllName = MakeUstr (BaseName (Tmp));
    ToAscii (BaseName (Tmp), gMods[gModCount].Name, 48); gMods[gModCount++].E = E;
    LeInsertTail (&B->LoadOrderListHead, &E->InLoadOrderLinks);
    NT_BOOT_DRIVER *Bd = AllocateZeroPool (sizeof *Bd);
    Bd->FilePath = MakeUstr (Tmp); Bd->LdrEntry = E;
    if (Nsvc) { CHAR16 Rp[160]; UnicodeSPrint (Rp, sizeof Rp, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\%a", Svcs[i].Name); Bd->RegistryPath = MakeUstr (Rp); }
    LeInsertTail (&B->BootDriverListHead, &Bd->Link);
  }
  Print (L"imports:\n");
  gLoadOrder = &B->LoadOrderListHead; StrCpyS (gDrvDir, ARRAY_SIZE (gDrvDir), DrvDir);
  for (UINTN i = 0; i < gModCount; i++) { ToAscii (L"", Who, 1); if (ResolveImports (gMods[i].E, gMods[i].Name)) return EFI_LOAD_ERROR; }

  Print (L"system hive / nls:\n");
  if (HiveBuf) { B->RegistryBase = HiveBuf; B->RegistryLength = (UINT32)HiveSize; Print (L"  SYSTEM hive: %u bytes @0x%08x\n", HiveSize, (UINT32)(UINTN)HiveBuf); }
  else Print (L"  no SYSTEM hive\n");
  NT_NLS *Nls = AllocateZeroPool (sizeof *Nls);
  {
    /* The kernel copies InitNlsTableSize bytes (sum of LoaderNlsData descriptors) starting at AnsiCodePageData and
       addresses OEM/case tables by pointer difference: all three must sit contiguously in one NlsData block. */
    CHAR16 *Nm[3] = { L"C_1252.NLS", L"C_437.NLS", L"L_INTL.NLS" }; VOID *Fb[3]; UINTN Fs[3]; UINTN Tot = 0;
    for (UINTN k = 0; k < 3; k++) {
      UnicodeSPrint (Tmp, sizeof Tmp, L"%s\\%s", Sys32, Nm[k]);
      if (EFI_ERROR (ReadFile (Tmp, &Fb[k], &Fs[k]))) { Fb[k] = NULL; Fs[k] = 0; }
      Tot += (Fs[k] + 15) & ~15u;
    }
    EFI_PHYSICAL_ADDRESS NA;
    if (Tot && !EFI_ERROR (LowAllocate (EfiPalCode, (Tot + 4095) >> 12, &NA))) {
      UINT8 *P = (UINT8 *)(UINTN)((UINT32)NA - gBias); SetMem (P, ((Tot + 4095) >> 12) << 12, 0);
      VOID **Dst[3] = { &Nls->Ansi, &Nls->Oem, &Nls->UnicodeCase }; UINT32 *Ln[3] = { &Nls->AnsiLen, &Nls->OemLen, &Nls->CaseLen };
      for (UINTN k = 0; k < 3; k++) { if (Fb[k]) CopyMem (P, Fb[k], Fs[k]); *Dst[k] = P; *Ln[k] = (UINT32)Fs[k]; P += (Fs[k] + 15) & ~15u; }
    }
  }
  B->NlsData = Nls; Print (L"  nls: ansi=%u oem=%u case=%u bytes\n", Nls->AnsiLen, Nls->OemLen, Nls->CaseLen);

  B->ArcBootDeviceName = Dev; B->ArcHalDeviceName = Dev;
  B->NtBootPathName = Dup2 (NtPath, AsciiStrLen (NtPath) + 1); AsciiStrCatS (B->NtBootPathName, AsciiStrLen (NtPath) + 2, "\\");
  B->NtHalPathName = Dup ("\\"); B->LoadOptions = Opts;

  { EFI_PHYSICAL_ADDRESS A;                                    /* loader code: the firmware may map data pages no-execute */
    S = LowAllocate (EfiLoaderCode, SWITCH_PAGES, &A); if (EFI_ERROR (S)) return S;
    gSwitch = (UINT8 *)(UINTN)((UINT32)A - gBias); }
  S = BuildPageTables (); if (EFI_ERROR (S)) { Print (L"page tables: %r\n", S); return S; }
  Print (L"page tables: L1 @0x%08x, %u image mappings\n", (UINT32)(UINTN)gL1, (UINT32)gMapCount);
  Print (L"handoff: ExitBootServices, jumping to kernel (entry 0x%08x, LoaderBlock 0x%08x)...\n", K->EntryPoint, (UINT32)(UINTN)B);
  FindFrameBuffer ();
  UINTN PoolMax = 256, Key;
  NT_MDL *Pool = AllocateZeroPool (PoolMax * sizeof (NT_MDL));
  S = BuildMemory (&B->MemoryDescriptorListHead, Pool, PoolMax, &Key);
  if (EFI_ERROR (S)) { Print (L"memory map: %r\n", S); return S; }
  S = gBS->ExitBootServices (Image, Key);
  if (EFI_ERROR (S)) {                       /* map changed: rebuild once and retry */
    S = BuildMemory (&B->MemoryDescriptorListHead, Pool, PoolMax, &Key);
    if (!EFI_ERROR (S)) S = gBS->ExitBootServices (Image, Key);
    if (EFI_ERROR (S)) return S;
  }
  InstallPageTables (K->EntryPoint, B);              /* KiSystemStartup(LoaderBlock); thumb bit is in the entry address */
  for (;;) ;
}
