/* Minimal read-only regf (NT registry hive) reader: enough for the boot loader
 * (Select\Current, ControlSet\Services, ServiceGroupOrder). Format: hbin cells at file+0x1000. */
#include "Hive.h"

static UINT8 *Cell (HIVE *H, UINT32 Off) { UINTN P = 0x1000 + (UINTN)Off + 4; return (P < H->Size) ? H->Base + P : 0; }
static UINT16 R16 (UINT8 *P) { return (UINT16)(P[0] | (P[1] << 8)); }
static UINT32 R32 (UINT8 *P) { return P[0] | (P[1] << 8) | ((UINT32)P[2] << 16) | ((UINT32)P[3] << 24); }
static int Lower (int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int Eq (const CHAR8 *A, const CHAR8 *B) { while (*A && *B && Lower (*A) == Lower (*B)) { A++; B++; } return *A == *B; }

int HiveOpen (HIVE *H, void *File, UINTN Size)
{
  UINT8 *B = File;
  if (Size < 0x2000 || B[0] != 'r' || B[1] != 'e' || B[2] != 'g' || B[3] != 'f') return 0;
  H->Base = B; H->Size = Size; H->Root = R32 (B + 0x24);
  UINT8 *N = Cell (H, H->Root);
  return N && N[0] == 'n' && N[1] == 'k';
}

int HiveKeyName (HIVE *H, UINT32 Key, CHAR8 *Out, int Max)
{
  UINT8 *N = Cell (H, Key); if (!N) return 0;
  int L = R16 (N + 0x48), i = 0;
  if (!(R16 (N + 2) & 0x20)) return 0;            /* only ascii-compressed names */
  for (; i < L && i + 1 < Max; i++) Out[i] = (CHAR8)N[0x4C + i];
  Out[i] = 0; return i;
}

static int ListWalk (HIVE *H, UINT32 ListOff, UINT32 *Out, int Max, int N0)
{
  UINT8 *L = Cell (H, ListOff); if (!L) return N0;
  int Cnt = R16 (L + 2), n = N0;
  if (L[0] == 'l' && (L[1] == 'f' || L[1] == 'h')) { for (int i = 0; i < Cnt && n < Max; i++) Out[n++] = R32 (L + 4 + i * 8); }
  else if (L[0] == 'l' && L[1] == 'i')              { for (int i = 0; i < Cnt && n < Max; i++) Out[n++] = R32 (L + 4 + i * 4); }
  else if (L[0] == 'r' && L[1] == 'i')              { for (int i = 0; i < Cnt; i++) n = ListWalk (H, R32 (L + 4 + i * 4), Out, Max, n); }
  return n;
}

int HiveSubkeys (HIVE *H, UINT32 Key, UINT32 *Out, int Max)
{
  UINT8 *N = Cell (H, Key); if (!N || R32 (N + 0x14) == 0) return 0;
  return ListWalk (H, R32 (N + 0x1C), Out, Max, 0);
}

UINT32 HiveFindKey (HIVE *H, UINT32 Key, const CHAR8 *Name)
{
  static UINT32 Subs[4096]; UINT32 Local[512]; int n; CHAR8 Nm[128];
  (void)Subs;
  n = HiveSubkeys (H, Key, Local, 512);
  for (int i = 0; i < n; i++) if (HiveKeyName (H, Local[i], Nm, sizeof Nm) && Eq (Nm, Name)) return Local[i];
  return 0;
}

int HiveGetValue (HIVE *H, UINT32 Key, const CHAR8 *Name, UINT32 *Type, UINT8 **Data, UINT32 *Len)
{
  UINT8 *N = Cell (H, Key); if (!N) return 0;
  UINT32 Cnt = R32 (N + 0x24); if (!Cnt) return 0;
  UINT8 *VL = Cell (H, R32 (N + 0x28)); if (!VL) return 0;
  for (UINT32 i = 0; i < Cnt; i++) {
    UINT8 *V = Cell (H, R32 (VL + i * 4)); if (!V || V[0] != 'v' || V[1] != 'k') continue;
    int NL = R16 (V + 2); CHAR8 Nm[128]; int k = 0;
    if (!(R16 (V + 0x10) & 1)) continue;                              /* ascii name only */
    for (; k < NL && k < 127; k++) { Nm[k] = (CHAR8)V[0x14 + k]; }
    Nm[k] = 0;
    if (!Eq (Nm, Name)) continue;
    UINT32 DL = R32 (V + 4); *Type = R32 (V + 0xC);
    if (DL & 0x80000000) { *Len = DL & 0x7FFFFFFF; *Data = V + 8; }  /* inline data */
    else { *Len = DL; *Data = Cell (H, R32 (V + 8)); }
    return *Data != 0;
  }
  return 0;
}

int HiveGetDword (HIVE *H, UINT32 Key, const CHAR8 *Name, UINT32 *V)
{
  UINT32 T, L; UINT8 *D;
  if (!HiveGetValue (H, Key, Name, &T, &D, &L) || T != REG_DWORD || L < 4) return 0;
  *V = R32 (D); return 1;
}

int HiveGetString (HIVE *H, UINT32 Key, const CHAR8 *Name, CHAR8 *Out, int Max)
{
  UINT32 T, L; UINT8 *D; int i = 0;
  if (!HiveGetValue (H, Key, Name, &T, &D, &L) || (T != REG_SZ && T != REG_EXPAND_SZ)) return 0;
  for (; i * 2 + 1 < (int)L && D[i * 2] && i + 1 < Max; i++) Out[i] = (CHAR8)D[i * 2];
  Out[i] = 0; return 1;
}
