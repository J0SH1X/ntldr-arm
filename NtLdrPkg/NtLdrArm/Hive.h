#ifndef NTLDR_HIVE_H
#define NTLDR_HIVE_H
#ifdef HOST
#include <stdint.h>
#include <string.h>
typedef uint8_t UINT8; typedef uint16_t UINT16; typedef uint32_t UINT32; typedef unsigned long UINTN;
typedef char CHAR8; typedef unsigned short CHAR16;
#define STATIC static
#endif
typedef struct { UINT8 *Base; UINTN Size; UINT32 Root; } HIVE;
#define REG_SZ 1
#define REG_EXPAND_SZ 2
#define REG_MULTI_SZ 7
#define REG_DWORD 4
int  HiveOpen (HIVE *H, void *File, UINTN Size);
UINT32 HiveFindKey (HIVE *H, UINT32 Key, const CHAR8 *Name);                 /* 0 = not found */
int  HiveSubkeys (HIVE *H, UINT32 Key, UINT32 *Out, int Max);                 /* returns count */
int  HiveKeyName (HIVE *H, UINT32 Key, CHAR8 *Out, int Max);
int  HiveGetValue (HIVE *H, UINT32 Key, const CHAR8 *Name, UINT32 *Type, UINT8 **Data, UINT32 *Len);
int  HiveGetDword (HIVE *H, UINT32 Key, const CHAR8 *Name, UINT32 *V);
int  HiveGetString (HIVE *H, UINT32 Key, const CHAR8 *Name, CHAR8 *Out, int Max); /* REG_SZ/EXPAND_SZ -> ascii */
#endif
