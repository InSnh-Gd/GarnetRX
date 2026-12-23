/*
 * GarnetRecover.c — Standalone OpenCore Misc -> Tools UEFI safe-boot & recovery tool.
 *
 * MIT License. NVRAM is always written through UEFI Runtime Services.
 *   [1] Safe Boot Once: sets safe boot-args, clears the pending uninstall and
 *       ESP status, preserves GarnetBootWatchdog, and writes zero ESP files.
 *   [2] Safe Boot & Uninstall Garnet: sets safe boot-args, arms the uninstall,
 *       clears GarnetBootWatchdog, then restores the validated
 *       config.plist.garnet-pre-garnet baseline on the exact ESP it booted from.
 *       The current config is first saved as config.plist.garnet-before-recover.
 *   [3] Emergency Safe Mode (-x): skips AuxiliaryKernelExtensions.kc before
 *       OSKext::__start runs, clears pending recovery flags, and writes zero
 *       ESP files.
 *   [4] Switch to Small-BAR Safe Fallback (ResizeAppleGpuBars = 0): backs up
 *       config.plist as config.plist.garnet-before-recover and patches only
 *       Booter -> Quirks -> ResizeAppleGpuBars to 0 (256 MiB) on the booted
 *       ESP, preserving all other OpenCore settings and NVRAM variables.
 *   [Esc]/[Q] Cancel: modifies zero NVRAM variables and zero ESP files.
 */
#include <stddef.h>
#include <stdint.h>

#include "garnet_recover_pure.h"

#define EFIAPI __attribute__((ms_abi))

typedef uint64_t EFI_STATUS;
typedef uint64_t UINTN;
typedef uint16_t CHAR16;
typedef uint8_t  BOOLEAN;
typedef void    *EFI_HANDLE;
typedef void    *EFI_EVENT;
typedef uint32_t EFI_MEMORY_TYPE;

typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
typedef struct EFI_FILE_IO_TOKEN EFI_FILE_IO_TOKEN;
typedef struct EFI_SYSTEM_TABLE EFI_SYSTEM_TABLE;

#define EFI_ERROR_BIT        (1ULL << 63)
#define EFI_SUCCESS          0ULL
#define EFI_INVALID_PARAMETER (EFI_ERROR_BIT | 2ULL)
#define EFI_BUFFER_TOO_SMALL (EFI_ERROR_BIT | 5ULL)
#define EFI_DEVICE_ERROR     (EFI_ERROR_BIT | 7ULL)
#define EFI_NOT_FOUND        (EFI_ERROR_BIT | 14ULL)

#define EFI_VARIABLE_NON_VOLATILE       0x00000001u
#define EFI_VARIABLE_BOOTSERVICE_ACCESS 0x00000002u
#define EFI_VARIABLE_RUNTIME_ACCESS     0x00000004u

#define EFI_ATTR_NV_BS_RT (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)
#define EFI_ATTR_BS_RT    (EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

#define EFI_LOADER_DATA 2u

#define EFI_FILE_MODE_READ   0x0000000000000001ULL
#define EFI_FILE_MODE_WRITE  0x0000000000000002ULL
#define EFI_FILE_MODE_CREATE 0x8000000000000000ULL

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    uint16_t ScanCode;
    CHAR16   UnicodeChar;
} EFI_INPUT_KEY;

typedef struct {
    uint16_t Year;
    uint8_t  Month;
    uint8_t  Day;
    uint8_t  Hour;
    uint8_t  Minute;
    uint8_t  Second;
    uint8_t  Pad1;
    uint32_t Nanosecond;
    int16_t  TimeZone;
    uint8_t  Daylight;
    uint8_t  Pad2;
} EFI_TIME;

typedef struct {
    uint64_t Size;
    uint64_t FileSize;
    uint64_t PhysicalSize;
    EFI_TIME CreateTime;
    EFI_TIME LastAccessTime;
    EFI_TIME ModificationTime;
    uint64_t Attribute;
    CHAR16   FileName[1];
} EFI_FILE_INFO;

typedef struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, BOOLEAN ExtendedVerification);
    EFI_STATUS (EFIAPI *ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key);
    EFI_EVENT WaitForKey;
};

typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, BOOLEAN ExtendedVerification);
    EFI_STATUS (EFIAPI *OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, const CHAR16 *String);
    EFI_STATUS (EFIAPI *TestString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, const CHAR16 *String);
    void *QueryMode;
    void *SetMode;
    EFI_STATUS (EFIAPI *SetAttribute)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, UINTN Attribute);
    EFI_STATUS (EFIAPI *ClearScreen)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This);
};

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *GetTime;
    void *SetTime;
    void *GetWakeupTime;
    void *SetWakeupTime;
    void *SetVirtualAddressMap;
    void *ConvertPointer;
    EFI_STATUS (EFIAPI *GetVariable)(
        const CHAR16 *VariableName,
        EFI_GUID     *VendorGuid,
        uint32_t     *Attributes,
        UINTN        *DataSize,
        void         *Data
    );
    void *GetNextVariableName;
    EFI_STATUS (EFIAPI *SetVariable)(
        const CHAR16 *VariableName,
        EFI_GUID     *VendorGuid,
        uint32_t      Attributes,
        UINTN         DataSize,
        const void   *Data
    );
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *RaiseTPL;
    void *RestoreTPL;
    void *AllocatePages;
    void *FreePages;
    void *GetMemoryMap;
    EFI_STATUS (EFIAPI *AllocatePool)(EFI_MEMORY_TYPE PoolType, UINTN Size, void **Buffer);
    void (EFIAPI *FreePool)(void *Buffer);
    void *CreateEvent;
    void *SetTimer;
    EFI_STATUS (EFIAPI *WaitForEvent)(UINTN NumberOfEvents, EFI_EVENT *Event, UINTN *Index);
    void *SignalEvent;
    void *CloseEvent;
    void *CheckEvent;
    void *InstallProtocolInterface;
    void *ReinstallProtocolInterface;
    void *UninstallProtocolInterface;
    EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE Handle, EFI_GUID *Protocol, void **Interface);
} EFI_BOOT_SERVICES;

typedef struct {
    uint32_t Revision;
    EFI_HANDLE       ParentHandle;
    EFI_SYSTEM_TABLE *SystemTable;
    EFI_HANDLE       DeviceHandle;
    void            *FilePath;
    void            *Reserved;
    uint32_t         LoadOptionsSize;
    void            *LoadOptions;
} EFI_LOADED_IMAGE_PROTOCOL;

struct EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (EFIAPI *Open)(
        EFI_FILE_PROTOCOL *This,
        EFI_FILE_PROTOCOL **NewHandle,
        const CHAR16 *FileName,
        uint64_t OpenMode,
        uint64_t Attributes
    );
    EFI_STATUS (EFIAPI *Close)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (EFIAPI *Delete)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (EFIAPI *Read)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    EFI_STATUS (EFIAPI *Write)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    EFI_STATUS (EFIAPI *GetPosition)(EFI_FILE_PROTOCOL *This, uint64_t *Position);
    EFI_STATUS (EFIAPI *SetPosition)(EFI_FILE_PROTOCOL *This, uint64_t Position);
    EFI_STATUS (EFIAPI *GetInfo)(EFI_FILE_PROTOCOL *This, EFI_GUID *InformationType, UINTN *BufferSize, void *Buffer);
    EFI_STATUS (EFIAPI *SetInfo)(EFI_FILE_PROTOCOL *This, EFI_GUID *InformationType, UINTN BufferSize, void *Buffer);
    EFI_STATUS (EFIAPI *Flush)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (EFIAPI *OpenEx)(
        EFI_FILE_PROTOCOL *This,
        EFI_FILE_PROTOCOL **NewHandle,
        const CHAR16 *FileName,
        uint64_t OpenMode,
        uint64_t Attributes,
        EFI_FILE_IO_TOKEN *Token
    );
    EFI_STATUS (EFIAPI *ReadEx)(EFI_FILE_PROTOCOL *This, EFI_FILE_IO_TOKEN *Token);
    EFI_STATUS (EFIAPI *WriteEx)(EFI_FILE_PROTOCOL *This, EFI_FILE_IO_TOKEN *Token);
    EFI_STATUS (EFIAPI *FlushEx)(EFI_FILE_PROTOCOL *This, EFI_FILE_IO_TOKEN *Token);
};

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (EFIAPI *OpenVolume)(
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This,
        EFI_FILE_PROTOCOL **Root
    );
};

struct EFI_SYSTEM_TABLE {
    EFI_TABLE_HEADER                 Hdr;
    CHAR16                          *FirmwareVendor;
    uint32_t                         FirmwareRevision;
    EFI_HANDLE                       ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *ConIn;
    EFI_HANDLE                       ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
    EFI_HANDLE                       StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
    EFI_RUNTIME_SERVICES            *RuntimeServices;
    EFI_BOOT_SERVICES               *BootServices;
};

_Static_assert(sizeof(EFI_TIME) == 16u, "EFI_TIME must be 16 bytes");
_Static_assert(offsetof(EFI_FILE_INFO, CreateTime) == 24u, "EFI_FILE_INFO CreateTime offset");
_Static_assert(offsetof(EFI_FILE_INFO, ModificationTime) == 56u, "EFI_FILE_INFO ModificationTime offset");
_Static_assert(offsetof(EFI_FILE_INFO, Attribute) == 72u, "EFI_FILE_INFO Attribute offset");
_Static_assert(offsetof(EFI_FILE_INFO, FileName) == 80u, "EFI_FILE_INFO FileName offset");
_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, DeviceHandle) == 24u, "LoadedImage DeviceHandle offset");

#define ASSERT_BOOT_SERVICES_SLOT(field, slot) \
    _Static_assert( \
        offsetof(EFI_BOOT_SERVICES, field) == sizeof(EFI_TABLE_HEADER) + (slot) * sizeof(void *), \
        "EFI_BOOT_SERVICES " #field " slot mismatch" \
    )
ASSERT_BOOT_SERVICES_SLOT(RaiseTPL, 0);
ASSERT_BOOT_SERVICES_SLOT(RestoreTPL, 1);
ASSERT_BOOT_SERVICES_SLOT(AllocatePages, 2);
ASSERT_BOOT_SERVICES_SLOT(FreePages, 3);
ASSERT_BOOT_SERVICES_SLOT(GetMemoryMap, 4);
ASSERT_BOOT_SERVICES_SLOT(AllocatePool, 5);
ASSERT_BOOT_SERVICES_SLOT(FreePool, 6);
ASSERT_BOOT_SERVICES_SLOT(CreateEvent, 7);
ASSERT_BOOT_SERVICES_SLOT(SetTimer, 8);
ASSERT_BOOT_SERVICES_SLOT(WaitForEvent, 9);
ASSERT_BOOT_SERVICES_SLOT(SignalEvent, 10);
ASSERT_BOOT_SERVICES_SLOT(CloseEvent, 11);
ASSERT_BOOT_SERVICES_SLOT(CheckEvent, 12);
ASSERT_BOOT_SERVICES_SLOT(InstallProtocolInterface, 13);
ASSERT_BOOT_SERVICES_SLOT(ReinstallProtocolInterface, 14);
ASSERT_BOOT_SERVICES_SLOT(UninstallProtocolInterface, 15);
ASSERT_BOOT_SERVICES_SLOT(HandleProtocol, 16);
#undef ASSERT_BOOT_SERVICES_SLOT

_Static_assert(
    offsetof(EFI_RUNTIME_SERVICES, GetVariable) == sizeof(EFI_TABLE_HEADER) + 6u * sizeof(void *),
    "EFI_RUNTIME_SERVICES GetVariable slot mismatch"
);
_Static_assert(
    offsetof(EFI_RUNTIME_SERVICES, SetVariable) == sizeof(EFI_TABLE_HEADER) + 8u * sizeof(void *),
    "EFI_RUNTIME_SERVICES SetVariable slot mismatch"
);
_Static_assert(offsetof(EFI_SYSTEM_TABLE, RuntimeServices) == 88u, "EFI_SYSTEM_TABLE RuntimeServices offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, BootServices) == 96u, "EFI_SYSTEM_TABLE BootServices offset");
_Static_assert(offsetof(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL, OpenVolume) == 8u, "SimpleFileSystem OpenVolume offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Open) == 8u, "FileProtocol Open offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Close) == 16u, "FileProtocol Close offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Delete) == 24u, "FileProtocol Delete offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Read) == 32u, "FileProtocol Read offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Write) == 40u, "FileProtocol Write offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, SetPosition) == 56u, "FileProtocol SetPosition offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, GetInfo) == 64u, "FileProtocol GetInfo offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, SetInfo) == 72u, "FileProtocol SetInfo offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Flush) == 80u, "FileProtocol Flush offset");

static EFI_GUID kLoadedImageProtocolGuid = {
    0x5B1B31A1u, 0x9562u, 0x11D2u, { 0x8Eu, 0x3Fu, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu }
};
static EFI_GUID kSimpleFileSystemProtocolGuid = {
    0x964E5B22u, 0x6459u, 0x11D2u, { 0x8Eu, 0x39u, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu }
};
static EFI_GUID kFileInfoGuid = {
    0x09576E92u, 0x6D3Fu, 0x11D2u, { 0x8Eu, 0x39u, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu }
};

static const CHAR16 kBootArgsName[] = u"boot-args";
static const CHAR16 kActionName[] = u"GarnetRecoverAction";
static const CHAR16 kWatchdogName[] = u"GarnetBootWatchdog";
static const CHAR16 kEspStatusName[] = u"GarnetRecoverEspStatus";
static const CHAR16 kPreGarnetPath[] = u"\\EFI\\OC\\config.plist.garnet-pre-garnet";
static const CHAR16 kConfigPath[] = u"\\EFI\\OC\\config.plist";
static const CHAR16 kSnapshotPath[] = u"\\EFI\\OC\\config.plist.garnet-before-recover";
static const CHAR16 kNewConfigPath[] = u"\\EFI\\OC\\config.plist.new";
static const CHAR16 kConfigName[] = u"config.plist";
static const CHAR16 kVaultPath[] = u"\\EFI\\OC\\vault.plist";

static void print_str(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString) {
        st->ConOut->OutputString(st->ConOut, s);
    }
}

static EFI_STATUS wait_key(EFI_SYSTEM_TABLE *st, EFI_INPUT_KEY *key) {
    if (!st || !st->ConIn || !st->ConIn->ReadKeyStroke) {
        return EFI_NOT_FOUND;
    }
    for (;;) {
        if (st->BootServices && st->BootServices->WaitForEvent && st->ConIn->WaitForKey) {
            UINTN idx = 0;
            EFI_EVENT ev = st->ConIn->WaitForKey;
            (void)st->BootServices->WaitForEvent(1, &ev, &idx);
        }
        EFI_STATUS rc = st->ConIn->ReadKeyStroke(st->ConIn, key);
        if (rc == EFI_SUCCESS) {
            return EFI_SUCCESS;
        }
    }
}

static EFI_STATUS set_nvram_var(
    EFI_RUNTIME_SERVICES *rt,
    const CHAR16         *name,
    EFI_GUID             *guid,
    const void           *data,
    UINTN                 size
) {
    EFI_STATUS rc = rt->SetVariable(name, guid, EFI_ATTR_NV_BS_RT, size, data);
    if (rc != EFI_SUCCESS) {
        rc = rt->SetVariable(name, guid, EFI_ATTR_BS_RT, size, data);
    }
    return rc;
}

static EFI_STATUS clear_nvram_var(EFI_RUNTIME_SERVICES *rt, const CHAR16 *name, EFI_GUID *guid) {
    EFI_STATUS rc = rt->SetVariable(name, guid, 0u, 0u, NULL);
    if (rc == EFI_SUCCESS || rc == EFI_NOT_FOUND) {
        return EFI_SUCCESS;
    }
    rc = rt->SetVariable(name, guid, EFI_ATTR_BS_RT, 0u, NULL);
    return (rc == EFI_SUCCESS || rc == EFI_NOT_FOUND) ? EFI_SUCCESS : rc;
}

static EFI_STATUS set_esp_status(EFI_SYSTEM_TABLE *st, const char *status) {
    EFI_GUID garnet_guid = GARNET_VENDOR_GUID_INIT;
    size_t len = 0u;
    while (status[len] != '\0') {
        len++;
    }
    return set_nvram_var(
        st->RuntimeServices,
        kEspStatusName,
        &garnet_guid,
        status,
        (UINTN)len
    );
}

static EFI_STATUS apply_safe_boot_args(EFI_SYSTEM_TABLE *st, bool bypass_auxkc_safe_mode) {
    EFI_GUID apple_guid = GARNET_APPLE_BOOT_GUID_INIT;
    char existing[GARNET_BOOT_ARGS_BUF_SIZE];
    char updated[GARNET_BOOT_ARGS_BUF_SIZE];
    UINTN existing_size = sizeof(existing) - 1u;
    uint32_t attrs = 0u;

    for (size_t i = 0; i < sizeof(existing); ++i) {
        existing[i] = '\0';
        updated[i] = '\0';
    }

    EFI_STATUS rc = st->RuntimeServices->GetVariable(
        kBootArgsName, &apple_guid, &attrs, &existing_size, existing
    );
    if (rc == EFI_NOT_FOUND) {
        existing_size = 0u;
    } else if (rc != EFI_SUCCESS) {
        print_str(st, u"ERROR: Failed to read NVRAM boot-args (buffer too large or firmware error).\r\n");
        return rc;
    }

    size_t updated_len = 0u;
    if (!garnet_recover_build_boot_args_mode(
            existing, (size_t)existing_size, bypass_auxkc_safe_mode, updated, sizeof(updated), &updated_len)) {
        print_str(st, u"ERROR: Updated boot-args would exceed 1023-byte limit; NVRAM unchanged.\r\n");
        return EFI_BUFFER_TOO_SMALL;
    }

    rc = set_nvram_var(st->RuntimeServices, kBootArgsName, &apple_guid, updated, (UINTN)updated_len);
    if (rc != EFI_SUCCESS) {
        print_str(st, u"ERROR: Failed to write NVRAM boot-args.\r\n");
    }
    return rc;
}

static EFI_STATUS open_booted_esp(
    EFI_SYSTEM_TABLE *st,
    EFI_HANDLE image_handle,
    EFI_FILE_PROTOCOL **root
) {
    *root = NULL;
    if (!st->BootServices || !st->BootServices->HandleProtocol) {
        return EFI_NOT_FOUND;
    }

    EFI_LOADED_IMAGE_PROTOCOL *loaded_image = NULL;
    EFI_STATUS rc = st->BootServices->HandleProtocol(
        image_handle,
        &kLoadedImageProtocolGuid,
        (void **)&loaded_image
    );
    if (rc != EFI_SUCCESS || loaded_image == NULL || loaded_image->DeviceHandle == NULL) {
        return rc != EFI_SUCCESS ? rc : EFI_NOT_FOUND;
    }

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    rc = st->BootServices->HandleProtocol(
        loaded_image->DeviceHandle,
        &kSimpleFileSystemProtocolGuid,
        (void **)&fs
    );
    if (rc != EFI_SUCCESS || fs == NULL || fs->OpenVolume == NULL) {
        return rc != EFI_SUCCESS ? rc : EFI_NOT_FOUND;
    }
    return fs->OpenVolume(fs, root);
}

static EFI_STATUS read_exact(EFI_FILE_PROTOCOL *file, void *buffer, size_t len) {
    uint8_t *bytes = (uint8_t *)buffer;
    UINTN total = 0u;
    while (total < (UINTN)len) {
        UINTN chunk = (UINTN)len - total;
        EFI_STATUS rc = file->Read(file, &chunk, bytes + total);
        if (rc != EFI_SUCCESS) {
            return rc;
        }
        if (chunk == 0u || chunk > (UINTN)len - total) {
            return EFI_DEVICE_ERROR;
        }
        total += chunk;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS write_exact(EFI_FILE_PROTOCOL *file, const void *buffer, size_t len) {
    const uint8_t *bytes = (const uint8_t *)buffer;
    UINTN total = 0u;
    while (total < (UINTN)len) {
        UINTN chunk = (UINTN)len - total;
        EFI_STATUS rc = file->Write(file, &chunk, (void *)(bytes + total));
        if (rc != EFI_SUCCESS) {
            return rc;
        }
        if (chunk == 0u || chunk > (UINTN)len - total) {
            return EFI_DEVICE_ERROR;
        }
        total += chunk;
    }
    return EFI_SUCCESS;
}

static bool bytes_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    for (size_t i = 0u; i < len; ++i) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static bool ascii_equal(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    for (;;) {
        if (*a != *b) {
            return false;
        }
        if (*a == '\0') {
            return true;
        }
        a++;
        b++;
    }
}

static EFI_STATUS read_file(
    EFI_BOOT_SERVICES *bs,
    EFI_FILE_PROTOCOL *root,
    const CHAR16 *path,
    uint8_t **out,
    size_t *out_len,
    size_t max_len
) {
    *out = NULL;
    *out_len = 0u;
    if (!bs || !bs->AllocatePool || !bs->FreePool || !root || !root->Open) {
        return EFI_INVALID_PARAMETER;
    }

    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS rc = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0u);
    if (rc != EFI_SUCCESS) {
        return rc;
    }
    if (!file->GetInfo || !file->Read || !file->Close) {
        (void)file->Close(file);
        return EFI_DEVICE_ERROR;
    }

    UINTN info_cap = 512u;
    void *info_buf = NULL;
    UINTN info_size = 0u;
    for (unsigned attempt = 0u; attempt < 2u; ++attempt) {
        rc = bs->AllocatePool(EFI_LOADER_DATA, info_cap, &info_buf);
        if (rc != EFI_SUCCESS) {
            break;
        }
        info_size = info_cap;
        rc = file->GetInfo(file, &kFileInfoGuid, &info_size, info_buf);
        if (rc == EFI_BUFFER_TOO_SMALL && info_size > info_cap && info_size <= 65536u) {
            bs->FreePool(info_buf);
            info_buf = NULL;
            info_cap = info_size;
            continue;
        }
        break;
    }
    if (rc != EFI_SUCCESS ||
        info_size < offsetof(EFI_FILE_INFO, FileName) + sizeof(CHAR16)) {
        if (info_buf) {
            bs->FreePool(info_buf);
        }
        (void)file->Close(file);
        return rc != EFI_SUCCESS ? rc : EFI_DEVICE_ERROR;
    }

    const EFI_FILE_INFO *info = (const EFI_FILE_INFO *)info_buf;
    const uint64_t file_size = info->FileSize;
    bs->FreePool(info_buf);

    if (file_size > max_len) {
        (void)file->Close(file);
        return EFI_BUFFER_TOO_SMALL;
    }
    if (file_size == 0u) {
        return file->Close(file);
    }

    uint8_t *data = NULL;
    rc = bs->AllocatePool(EFI_LOADER_DATA, (UINTN)file_size, (void **)&data);
    if (rc == EFI_SUCCESS) {
        rc = read_exact(file, data, (size_t)file_size);
    }
    const EFI_STATUS close_rc = file->Close(file);
    if (rc == EFI_SUCCESS && close_rc != EFI_SUCCESS) {
        rc = close_rc;
    }
    if (rc != EFI_SUCCESS) {
        if (data) {
            bs->FreePool(data);
        }
        return rc;
    }

    *out = data;
    *out_len = (size_t)file_size;
    return EFI_SUCCESS;
}

static EFI_STATUS delete_file_if_exists(EFI_FILE_PROTOCOL *root, const CHAR16 *path) {
    if (!root || !root->Open) {
        return EFI_INVALID_PARAMETER;
    }
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS rc = root->Open(
        root,
        &file,
        path,
        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE,
        0u
    );
    if (rc == EFI_NOT_FOUND) {
        return EFI_SUCCESS;
    }
    if (rc != EFI_SUCCESS || !file->Delete) {
        if (rc == EFI_SUCCESS && file->Close) {
            (void)file->Close(file);
        }
        return rc != EFI_SUCCESS ? rc : EFI_DEVICE_ERROR;
    }
    // UEFI EFI_FILE_PROTOCOL.Delete() always closes the handle, even on error.
    // Some FAT drivers return EFI_WARN_DELETE_FAILURE (2) if an entry is still referenced;
    // create_and_write_file() truncates via SetInfo(FileSize=0) so rewrite stays exact.
    rc = file->Delete(file);
    return (rc == 2ULL) ? EFI_SUCCESS : rc;
}

static EFI_STATUS truncate_file_to_zero(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *file) {
    if (!bs || !bs->AllocatePool || !bs->FreePool || !file || !file->GetInfo || !file->SetInfo) {
        return EFI_INVALID_PARAMETER;
    }

    UINTN info_cap = 512u;
    void *info_buf = NULL;
    UINTN info_size = 0u;
    EFI_STATUS rc = EFI_DEVICE_ERROR;
    for (unsigned attempt = 0u; attempt < 2u; ++attempt) {
        rc = bs->AllocatePool(EFI_LOADER_DATA, info_cap, &info_buf);
        if (rc != EFI_SUCCESS) {
            break;
        }
        info_size = info_cap;
        rc = file->GetInfo(file, &kFileInfoGuid, &info_size, info_buf);
        if (rc == EFI_BUFFER_TOO_SMALL && info_size > info_cap && info_size <= 65536u) {
            bs->FreePool(info_buf);
            info_buf = NULL;
            info_cap = info_size;
            continue;
        }
        break;
    }
    if (rc != EFI_SUCCESS ||
        info_size < offsetof(EFI_FILE_INFO, FileName) + sizeof(CHAR16)) {
        if (info_buf) {
            bs->FreePool(info_buf);
        }
        return rc != EFI_SUCCESS ? rc : EFI_DEVICE_ERROR;
    }

    EFI_FILE_INFO *info = (EFI_FILE_INFO *)info_buf;
    if (info->FileSize != 0u) {
        // UEFI FAT drivers can reopen an existing file after Delete() without shrinking it;
        // explicitly truncate FileSize via SetInfo so shorter baselines never keep trailing bytes.
        info->FileSize = 0u;
        info->Attribute &= ~1ULL; // Clear EFI_FILE_READ_ONLY if set.
        rc = file->SetInfo(file, &kFileInfoGuid, info_size, info_buf);
    }
    bs->FreePool(info_buf);
    if (rc == EFI_SUCCESS && file->SetPosition) {
        rc = file->SetPosition(file, 0u);
    }
    return rc;
}

static EFI_STATUS create_and_write_file(
    EFI_BOOT_SERVICES *bs,
    EFI_FILE_PROTOCOL *root,
    const CHAR16 *path,
    const uint8_t *data,
    size_t len
) {
    if (!root || !root->Open) {
        return EFI_INVALID_PARAMETER;
    }
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS rc = root->Open(
        root,
        &file,
        path,
        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
        0u
    );
    if (rc != EFI_SUCCESS) {
        return rc;
    }
    if (!file->Write || !file->Flush || !file->Close) {
        (void)file->Close(file);
        return EFI_DEVICE_ERROR;
    }

    rc = truncate_file_to_zero(bs, file);
    if (rc == EFI_SUCCESS) {
        rc = write_exact(file, data, len);
    }
    if (rc == EFI_SUCCESS) {
        rc = file->Flush(file);
    }
    const EFI_STATUS close_rc = file->Close(file);
    if (rc == EFI_SUCCESS && close_rc != EFI_SUCCESS) {
        rc = close_rc;
    }
    if (rc == EFI_SUCCESS && root->Flush) {
        (void)root->Flush(root);
    }
    return rc;
}

typedef struct {
    EFI_SYSTEM_TABLE  *st;
    EFI_FILE_PROTOCOL *root;
} esp_kext_probe_ctx_t;

static bool esp_kext_exists_cb(
    void *raw_ctx,
    const uint8_t *bundle_path,
    size_t bundle_path_len,
    const uint8_t *plist_path,
    size_t plist_path_len
) {
    esp_kext_probe_ctx_t *ctx = (esp_kext_probe_ctx_t *)raw_ctx;
    if (!ctx || !ctx->root || !ctx->root->Open || !bundle_path || bundle_path_len == 0u) {
        return false;
    }
    /* Reject path traversal or non-ASCII/control bytes so only clean relative kext paths probe. */
    static const CHAR16 kPrefix[] = u"\\EFI\\OC\\Kexts\\";
    CHAR16 full_path[384];
    size_t pos = 0u;
    const size_t cap = (sizeof(full_path) / sizeof(full_path[0])) - 1u;
    for (size_t i = 0u; kPrefix[i] != 0u; ++i) {
        full_path[pos++] = kPrefix[i];
    }
    for (size_t i = 0u; i < bundle_path_len; ++i) {
        const uint8_t c = bundle_path[i];
        if (c < 0x20u || c >= 0x7Fu || pos >= cap) {
            return false;
        }
        if (c == '.' && i + 1u < bundle_path_len && bundle_path[i + 1u] == '.') {
            return false;
        }
        full_path[pos++] = (c == '/') ? (CHAR16)'\\' : (CHAR16)c;
    }
    if (plist_path != NULL && plist_path_len > 0u) {
        if (pos >= cap) {
            return false;
        }
        full_path[pos++] = (CHAR16)'\\';
        for (size_t i = 0u; i < plist_path_len; ++i) {
            const uint8_t c = plist_path[i];
            if (c < 0x20u || c >= 0x7Fu || pos >= cap) {
                return false;
            }
            if (c == '.' && i + 1u < plist_path_len && plist_path[i + 1u] == '.') {
                return false;
            }
            full_path[pos++] = (c == '/') ? (CHAR16)'\\' : (CHAR16)c;
        }
    }
    full_path[pos] = 0u;

    EFI_FILE_PROTOCOL *f = NULL;
    const EFI_STATUS rc = ctx->root->Open(ctx->root, &f, full_path, EFI_FILE_MODE_READ, 0u);
    if (rc == EFI_SUCCESS && f != NULL) {
        if (f->Close) {
            (void)f->Close(f);
        }
        return true;
    }

    print_str(ctx->st, u"Disabled missing kext in restored baseline: ");
    CHAR16 name_buf[128];
    size_t n = 0u;
    for (size_t i = 0u; i < bundle_path_len && n + 1u < (sizeof(name_buf) / sizeof(name_buf[0])); ++i) {
        const uint8_t c = bundle_path[i];
        name_buf[n++] = (c >= 0x20u && c < 0x7Fu) ? (CHAR16)c : (CHAR16)'?';
    }
    name_buf[n] = 0u;
    print_str(ctx->st, name_buf);
    print_str(ctx->st, u"\r\n");
    return false;
}

typedef struct {
    EFI_BOOT_SERVICES *bs;
    EFI_FILE_PROTOCOL *root;
} esp_config_ctx_t;

static const CHAR16 *esp_config_path(garnet_config_file_t file) {
    return (file == GARNET_CONFIG_NEW) ? kNewConfigPath : kConfigPath;
}

static bool esp_config_write(void *raw, garnet_config_file_t file, const uint8_t *data, size_t len) {
    esp_config_ctx_t *ctx = (esp_config_ctx_t *)raw;
    return create_and_write_file(ctx->bs, ctx->root, esp_config_path(file), data, len) == EFI_SUCCESS;
}

static bool esp_config_matches(void *raw, garnet_config_file_t file, const uint8_t *data, size_t len) {
    esp_config_ctx_t *ctx = (esp_config_ctx_t *)raw;
    uint8_t *actual = NULL;
    size_t actual_len = 0u;
    const bool same =
        read_file(ctx->bs, ctx->root, esp_config_path(file), &actual, &actual_len, len) == EFI_SUCCESS &&
        actual_len == len && bytes_equal(actual, data, len);
    if (actual) {
        ctx->bs->FreePool(actual);
    }
    return same;
}

static bool esp_config_remove(void *raw, garnet_config_file_t file) {
    esp_config_ctx_t *ctx = (esp_config_ctx_t *)raw;
    return delete_file_if_exists(ctx->root, esp_config_path(file)) == EFI_SUCCESS;
}

static bool esp_config_rename(void *raw) {
    esp_config_ctx_t *ctx = (esp_config_ctx_t *)raw;
    EFI_FILE_PROTOCOL *file = NULL;
    if (ctx->root->Open(ctx->root, &file, kNewConfigPath,
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0u) != EFI_SUCCESS || file == NULL) {
        return false;
    }
    uint64_t storage[64]; /* EFI_FILE_INFO with a short name */
    UINTN size = sizeof(storage);
    bool renamed = false;
    if (file->GetInfo && file->SetInfo &&
        file->GetInfo(file, &kFileInfoGuid, &size, storage) == EFI_SUCCESS) {
        EFI_FILE_INFO *info = (EFI_FILE_INFO *)storage;
        const size_t name_chars = sizeof(kConfigName) / sizeof(kConfigName[0]);
        for (size_t i = 0u; i < name_chars; ++i) {
            info->FileName[i] = kConfigName[i];
        }
        info->Size = offsetof(EFI_FILE_INFO, FileName) + sizeof(kConfigName);
        renamed = file->SetInfo(file, &kFileInfoGuid, (UINTN)info->Size, info) == EFI_SUCCESS;
    }
    (void)file->Close(file);
    if (renamed && ctx->root->Flush) {
        (void)ctx->root->Flush(ctx->root);
    }
    return renamed;
}

/* Puts `next` into config.plist and says on screen what state the ESP is in if it cannot. */
static bool replace_esp_config(
    EFI_SYSTEM_TABLE *st,
    EFI_FILE_PROTOCOL *root,
    const uint8_t *next,
    size_t next_len,
    const uint8_t *previous,
    size_t previous_len
) {
    static const garnet_config_ops_t ops = {
        esp_config_write, esp_config_matches, esp_config_remove, esp_config_rename
    };
    esp_config_ctx_t ctx = { st->BootServices, root };
    switch (garnet_recover_replace_config(&ops, &ctx, next, next_len, previous, previous_len)) {
    case GARNET_REPLACE_OK:
        return true;
    case GARNET_REPLACE_UNCHANGED:
        print_str(st, u"ERROR: Could not write the new config.plist; it was not changed.\r\n");
        return false;
    case GARNET_REPLACE_ROLLED_BACK:
        print_str(st, u"ERROR: Could not write the new config.plist; the previous one was put back.\r\n");
        return false;
    default:
        print_str(st, u"ERROR: EFI/OC/config.plist is missing or incomplete. DO NOT REBOOT into OpenCore\r\n");
        print_str(st, u"       before repairing it: from another system, copy config.plist.new or\r\n");
        print_str(st, u"       config.plist.garnet-before-recover in EFI/OC to config.plist.\r\n");
        return false;
    }
}

/* OpenCore verifies EFI/OC against vault.plist whenever that file exists, so writing anything
 * there would stop the next boot, this tool included. Only a definite "not found" allows writes. */
static bool esp_is_vaulted(EFI_SYSTEM_TABLE *st, EFI_FILE_PROTOCOL *root) {
    EFI_FILE_PROTOCOL *file = NULL;
    const EFI_STATUS rc = root->Open(root, &file, kVaultPath, EFI_FILE_MODE_READ, 0u);
    if (rc == EFI_NOT_FOUND) {
        return false;
    }
    if (rc == EFI_SUCCESS && file != NULL && file->Close) {
        (void)file->Close(file);
    }
    print_str(st, u"OpenCore is vaulted (EFI/OC/vault.plist exists or could not be ruled out).\r\n");
    print_str(st, u"Changing any file would stop OpenCore from booting; ESP remains untouched.\r\n");
    return true;
}

static const char *restore_booted_esp(EFI_SYSTEM_TABLE *st, EFI_HANDLE image_handle) {
    print_str(st, u"Restoring validated OpenCore baseline on the booted ESP...\r\n");

    EFI_FILE_PROTOCOL *root = NULL;
    EFI_STATUS rc = open_booted_esp(st, image_handle, &root);
    if (rc != EFI_SUCCESS || root == NULL) {
        print_str(st, u"ERROR: Could not open the ESP this recovery tool was booted from.\r\n");
        print_str(st, u"       Ensure Misc -> Tools -> RealPath is true for GarnetRecover.efi.\r\n");
        print_str(st, u"       No ESP files were changed.\r\n");
        return GARNET_ESP_STATUS_ERROR;
    }

    uint8_t *pre_garnet = NULL;
    size_t pre_garnet_len = 0u;
    uint8_t *sanitized = NULL;
    size_t sanitized_len = 0u;
    size_t disabled_missing = 0u;
    uint8_t *current = NULL;
    size_t current_len = 0u;
    const char *result = GARNET_ESP_STATUS_ERROR;

    if (esp_is_vaulted(st, root)) {
        result = GARNET_ESP_STATUS_SKIPPED_VAULTED;
        goto done;
    }

    rc = read_file(
        st->BootServices,
        root,
        kPreGarnetPath,
        &pre_garnet,
        &pre_garnet_len,
        GARNET_PLIST_MAX_BYTES
    );
    if (rc == EFI_NOT_FOUND) {
        print_str(st, u"No config.plist.garnet-pre-garnet baseline exists on this ESP.\r\n");
        print_str(st, u"ESP remains untouched; system-disk uninstall can still proceed safely.\r\n");
        result = GARNET_ESP_STATUS_SKIPPED_NO_BACKUP;
        goto done;
    }
    if (rc == EFI_BUFFER_TOO_SMALL) {
        print_str(st, u"Baseline backup exceeds the 4 MiB safety limit; ESP remains untouched.\r\n");
        result = GARNET_ESP_STATUS_SKIPPED_INVALID_BACKUP;
        goto done;
    }
    if (rc != EFI_SUCCESS) {
        print_str(st, u"ERROR: Failed to read config.plist.garnet-pre-garnet; ESP remains untouched.\r\n");
        goto done;
    }
    if (!garnet_recover_validate_plist_bytes(pre_garnet, pre_garnet_len)) {
        print_str(st, u"Baseline backup is not a valid plist envelope; ESP remains untouched.\r\n");
        result = GARNET_ESP_STATUS_SKIPPED_INVALID_BACKUP;
        goto done;
    }

    /* Disable any enabled Kernel -> Add kext in the baseline whose bundle is absent on disk
     * so OpenCore never halts on a deleted pre-Garnet kext after recovery. */
    const uint8_t *write_buf = pre_garnet;
    size_t write_len = pre_garnet_len;
    size_t san_cap = GARNET_PLIST_MAX_BYTES;
    if (pre_garnet_len <= GARNET_PLIST_MAX_BYTES - 4096u) {
        san_cap = pre_garnet_len + 4096u;
    }
    if (st->BootServices->AllocatePool(EFI_LOADER_DATA, (UINTN)san_cap, (void **)&sanitized) == EFI_SUCCESS &&
        sanitized != NULL) {
        esp_kext_probe_ctx_t probe_ctx;
        probe_ctx.st = st;
        probe_ctx.root = root;
        const garnet_plist_patch_status_t sst = garnet_recover_sanitize_missing_kexts(
            pre_garnet,
            pre_garnet_len,
            esp_kext_exists_cb,
            &probe_ctx,
            sanitized,
            san_cap,
            &sanitized_len,
            &disabled_missing
        );
        if (sst == GARNET_PLIST_PATCH_OK && sanitized_len > 0u) {
            write_buf = sanitized;
            write_len = sanitized_len;
        }
    }

    rc = read_file(
        st->BootServices,
        root,
        kConfigPath,
        &current,
        &current_len,
        GARNET_PLIST_MAX_BYTES
    );
    if (rc != EFI_SUCCESS || current_len == 0u) {
        print_str(st, u"ERROR: Failed to read the current config.plist; ESP remains untouched.\r\n");
        goto done;
    }

    rc = delete_file_if_exists(root, kSnapshotPath);
    if (rc == EFI_SUCCESS) {
        rc = create_and_write_file(st->BootServices, root, kSnapshotPath, current, current_len);
    }
    if (rc != EFI_SUCCESS) {
        print_str(st, u"ERROR: Failed to save config.plist.garnet-before-recover.\r\n");
        print_str(st, u"       config.plist was not replaced.\r\n");
        goto done;
    }
    print_str(st, u"Saved current config.plist as config.plist.garnet-before-recover.\r\n");

    if (!replace_esp_config(st, root, write_buf, write_len, current, current_len)) {
        goto done;
    }

    result = GARNET_ESP_STATUS_RESTORED;
    if (disabled_missing > 0u) {
        print_str(st, u"OK: config.plist restored from baseline (missing kext entries disabled) and verified.\r\n");
    } else {
        print_str(st, u"OK: config.plist restored from the validated baseline and verified byte-for-byte.\r\n");
    }

done:
    if (current) {
        st->BootServices->FreePool(current);
    }
    if (sanitized) {
        st->BootServices->FreePool(sanitized);
    }
    if (pre_garnet) {
        st->BootServices->FreePool(pre_garnet);
    }
    if (root && root->Close) {
        (void)root->Close(root);
    }
    return result;
}

static EFI_STATUS patch_booted_esp_small_bar(EFI_SYSTEM_TABLE *st, EFI_HANDLE image_handle) {
    print_str(st, u"Patching Booter -> Quirks -> ResizeAppleGpuBars to 0 on the booted ESP...\r\n");

    EFI_FILE_PROTOCOL *root = NULL;
    EFI_STATUS rc = open_booted_esp(st, image_handle, &root);
    if (rc != EFI_SUCCESS || root == NULL) {
        print_str(st, u"ERROR: Could not open the ESP this recovery tool was booted from.\r\n");
        print_str(st, u"       Ensure Misc -> Tools -> RealPath is true for GarnetRecover.efi.\r\n");
        print_str(st, u"       No ESP files were changed.\r\n");
        return rc != EFI_SUCCESS ? rc : EFI_NOT_FOUND;
    }

    uint8_t *current = NULL;
    size_t current_len = 0u;
    uint8_t *patched = NULL;
    size_t patched_len = 0u;

    if (esp_is_vaulted(st, root)) {
        print_str(st, u"Set ResizeAppleGpuBars to 0 from another system, then generate and sign the vault again.\r\n");
        rc = EFI_DEVICE_ERROR;
        goto done;
    }

    rc = read_file(
        st->BootServices,
        root,
        kConfigPath,
        &current,
        &current_len,
        GARNET_PLIST_MAX_BYTES
    );
    if (rc == EFI_NOT_FOUND) {
        print_str(st, u"ERROR: \\EFI\\OC\\config.plist was not found on this booted ESP.\r\n");
        print_str(st, u"       No ESP files were changed.\r\n");
        goto done;
    }
    if (rc == EFI_BUFFER_TOO_SMALL) {
        print_str(st, u"ERROR: config.plist exceeds the 4 MiB safety limit; ESP remains untouched.\r\n");
        goto done;
    }
    if (rc != EFI_SUCCESS || current == NULL || current_len == 0u) {
        print_str(st, u"ERROR: Failed to read \\EFI\\OC\\config.plist; ESP remains untouched.\r\n");
        rc = (rc != EFI_SUCCESS) ? rc : EFI_DEVICE_ERROR;
        goto done;
    }
    if (!garnet_recover_validate_plist_bytes(current, current_len)) {
        print_str(st, u"ERROR: config.plist failed XML plist envelope validation; ESP remains untouched.\r\n");
        rc = EFI_DEVICE_ERROR;
        goto done;
    }

    size_t out_cap = GARNET_PLIST_MAX_BYTES;
    if (current_len <= GARNET_PLIST_MAX_BYTES - GARNET_SMALL_BAR_PATCH_SLACK_BYTES) {
        out_cap = current_len + GARNET_SMALL_BAR_PATCH_SLACK_BYTES;
    }
    rc = st->BootServices->AllocatePool(EFI_LOADER_DATA, (UINTN)out_cap, (void **)&patched);
    if (rc != EFI_SUCCESS || patched == NULL) {
        print_str(st, u"ERROR: Failed to allocate buffer for patched config.plist; ESP remains untouched.\r\n");
        rc = (rc != EFI_SUCCESS) ? rc : EFI_DEVICE_ERROR;
        goto done;
    }

    const garnet_plist_patch_status_t pst = garnet_recover_patch_small_bar_plist(
        current,
        current_len,
        patched,
        out_cap,
        &patched_len
    );
    if (pst == GARNET_PLIST_PATCH_ALREADY_ZERO) {
        print_str(st, u"OK: Booter -> Quirks -> ResizeAppleGpuBars is already 0 (256 MiB Small-BAR).\r\n");
        print_str(st, u"    Zero ESP files or NVRAM variables were modified.\r\n");
        rc = EFI_SUCCESS;
        goto done;
    }
    if (pst == GARNET_PLIST_PATCH_MISSING_BOOTER) {
        print_str(st, u"ERROR: config.plist has no Booter dictionary; ESP remains untouched.\r\n");
        rc = EFI_DEVICE_ERROR;
        goto done;
    }
    if (pst == GARNET_PLIST_PATCH_BUFFER_TOO_SMALL) {
        print_str(st, u"ERROR: Patched config.plist would exceed the 4 MiB safety limit; ESP remains untouched.\r\n");
        rc = EFI_BUFFER_TOO_SMALL;
        goto done;
    }
    if (pst != GARNET_PLIST_PATCH_OK || patched_len == 0u) {
        print_str(st, u"ERROR: config.plist is malformed or ResizeAppleGpuBars is not a valid integer.\r\n");
        print_str(st, u"       Refusing to write; ESP remains untouched.\r\n");
        rc = EFI_DEVICE_ERROR;
        goto done;
    }

    rc = delete_file_if_exists(root, kSnapshotPath);
    if (rc == EFI_SUCCESS) {
        rc = create_and_write_file(st->BootServices, root, kSnapshotPath, current, current_len);
    }
    if (rc != EFI_SUCCESS) {
        print_str(st, u"ERROR: Failed to save config.plist.garnet-before-recover.\r\n");
        print_str(st, u"       config.plist was not modified.\r\n");
        goto done;
    }
    print_str(st, u"Saved current config.plist as config.plist.garnet-before-recover.\r\n");

    if (!replace_esp_config(st, root, patched, patched_len, current, current_len)) {
        rc = EFI_DEVICE_ERROR;
        goto done;
    }

    print_str(st, u"OK: Patched Booter -> Quirks -> ResizeAppleGpuBars to 0 (256 MiB Small-BAR)\r\n");
    print_str(st, u"    and verified config.plist byte-for-byte. All other settings preserved.\r\n");
    print_str(st, u"    Zero NVRAM variables were modified.\r\n\r\n");
    print_str(st, u"Next: REBOOT / RESTART your computer before booting macOS so OpenCore\r\n");
    print_str(st, u"      reloads the updated config.plist and applies 256 MiB Small-BAR.\r\n");
    rc = EFI_SUCCESS;

done:
    if (patched) {
        st->BootServices->FreePool(patched);
    }
    if (current) {
        st->BootServices->FreePool(current);
    }
    if (root && root->Close) {
        (void)root->Close(root);
    }
    return rc;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    static const char kUninstall[] = GARNET_RECOVER_ACTION_UNINSTALL;
    EFI_GUID garnet_guid = GARNET_VENDOR_GUID_INIT;

    if (!SystemTable || !SystemTable->RuntimeServices || !SystemTable->BootServices ||
        !SystemTable->ConIn || !SystemTable->ConOut) {
        return EFI_NOT_FOUND;
    }

    if (SystemTable->ConOut->ClearScreen) {
        (void)SystemTable->ConOut->ClearScreen(SystemTable->ConOut);
    }

    print_str(SystemTable, u"============================================================\r\n");
    print_str(SystemTable, u" Garnet Safe Boot & Recovery Tool\r\n");
    print_str(SystemTable, u"============================================================\r\n\r\n");
    print_str(SystemTable, u"  [1] Safe Boot Once\r\n");
    print_str(SystemTable, u"      Disable Garnet for this boot, preserve the watchdog counter,\r\n");
    print_str(SystemTable, u"      clear pending recovery flags, and make zero ESP disk writes.\r\n\r\n");
    print_str(SystemTable, u"  [2] Safe Boot & Uninstall Garnet\r\n");
    print_str(SystemTable, u"      Disable Garnet and uninstall system-disk files on the next boot.\r\n");
    print_str(SystemTable, u"      If a validated config.plist.garnet-pre-garnet exists on this\r\n");
    print_str(SystemTable, u"      booted ESP, save the current config as\r\n");
    print_str(SystemTable, u"      config.plist.garnet-before-recover, then restore and verify it.\r\n");
    print_str(SystemTable, u"      If no valid backup exists, the ESP remains untouched.\r\n\r\n");
    print_str(SystemTable, u"  [3] Emergency Safe Mode (-x, bypass AuxKC)\r\n");
    print_str(SystemTable, u"      Skip AuxiliaryKernelExtensions.kc completely if macOS panics\r\n");
    print_str(SystemTable, u"      during kext load (__start); zero ESP disk writes.\r\n\r\n");
    print_str(SystemTable, u"  [4] Switch to Small-BAR Safe Fallback (ResizeAppleGpuBars = 0)\r\n");
    print_str(SystemTable, u"      Patch Booter -> Quirks -> ResizeAppleGpuBars to 0 (256 MiB) in\r\n");
    print_str(SystemTable, u"      EFI/OC/config.plist after saving config.plist.garnet-before-recover.\r\n");
    print_str(SystemTable, u"      Preserves all other settings; use if a macOS update hangs Full-BAR.\r\n\r\n");
    print_str(SystemTable, u"  [Esc] / [Q] Cancel and return to OpenCore Picker\r\n\r\n");
    print_str(SystemTable, u"Select [1], [2], [3], [4], or [Esc]: ");

    EFI_INPUT_KEY key = { 0u, 0u };
    garnet_recover_choice_t choice = GARNET_MENU_IGNORE;
    while (choice == GARNET_MENU_IGNORE) {
        if (wait_key(SystemTable, &key) != EFI_SUCCESS) {
            return EFI_NOT_FOUND;
        }
        choice = garnet_recover_decode_key(key.ScanCode, key.UnicodeChar);
    }

    print_str(SystemTable, u"\r\n\r\n");

    if (choice == GARNET_MENU_CANCEL) {
        print_str(SystemTable, u"Cancelled. No NVRAM or disk changes made.\r\n");
        return EFI_SUCCESS;
    }

    if (choice == GARNET_MENU_FORCE_SMALL_BAR) {
        EFI_STATUS sb_rc = patch_booted_esp_small_bar(SystemTable, ImageHandle);
        print_str(SystemTable, u"\r\nPress any key to return to OpenCore Picker...");
        (void)wait_key(SystemTable, &key);
        return sb_rc;
    }

    const bool bypass_auxkc_safe_mode = (choice == GARNET_MENU_SAFE_MODE_NO_AUXKC);
    EFI_STATUS rc = apply_safe_boot_args(SystemTable, bypass_auxkc_safe_mode);
    if (rc != EFI_SUCCESS) {
        print_str(SystemTable, u"\r\nPress any key to return to OpenCore Picker...");
        (void)wait_key(SystemTable, &key);
        return rc;
    }

    if (choice == GARNET_MENU_SAFE_BOOT_ONCE || choice == GARNET_MENU_SAFE_MODE_NO_AUXKC) {
        const EFI_STATUS action_rc = clear_nvram_var(
            SystemTable->RuntimeServices, kActionName, &garnet_guid
        );
        const EFI_STATUS status_rc = clear_nvram_var(
            SystemTable->RuntimeServices, kEspStatusName, &garnet_guid
        );
        if (action_rc != EFI_SUCCESS || status_rc != EFI_SUCCESS) {
            print_str(SystemTable, u"WARNING: Could not clear all pending recovery flags in NVRAM.\r\n");
        }
        if (bypass_auxkc_safe_mode) {
            print_str(SystemTable, u"OK: Emergency Safe Mode boot-args set (-x garnet=0 garnet-aux=0).\r\n");
            print_str(SystemTable, u"    macOS will bypass AuxiliaryKernelExtensions.kc on the next boot.\r\n");
        } else {
            print_str(SystemTable, u"OK: Safe boot-args set (garnet=0 garnet-aux=0).\r\n");
        }
        print_str(SystemTable, u"    Pending recovery flags cleared; GarnetBootWatchdog preserved.\r\n");
        print_str(SystemTable, u"    Zero ESP disk writes were made.\r\n\r\n");
    } else {
        const EFI_STATUS status_clear_rc = clear_nvram_var(
            SystemTable->RuntimeServices, kEspStatusName, &garnet_guid
        );
        rc = set_nvram_var(
            SystemTable->RuntimeServices,
            kActionName,
            &garnet_guid,
            kUninstall,
            (UINTN)(sizeof(kUninstall) - 1u)
        );
        if (rc != EFI_SUCCESS) {
            print_str(SystemTable, u"ERROR: Safe boot-args were set, but failed to write GarnetRecoverAction.\r\n");
            print_str(SystemTable, u"       You can still boot macOS safely and run: sudo garnetctl uninstall\r\n");
            print_str(SystemTable, u"\r\nPress any key to return to OpenCore Picker...");
            (void)wait_key(SystemTable, &key);
            return rc;
        }

        const EFI_STATUS watchdog_rc = clear_nvram_var(
            SystemTable->RuntimeServices, kWatchdogName, &garnet_guid
        );
        if (watchdog_rc != EFI_SUCCESS) {
            print_str(SystemTable, u"WARNING: Could not clear GarnetBootWatchdog; the recovery daemon will retry.\r\n");
        }
        if (status_clear_rc != EFI_SUCCESS) {
            print_str(SystemTable, u"WARNING: Could not clear the previous GarnetRecoverEspStatus value.\r\n");
        }

        print_str(SystemTable, u"OK: Safe boot-args set and GarnetRecoverAction=uninstall armed.\r\n");
        print_str(SystemTable, u"    GarnetBootWatchdog cleared.\r\n\r\n");

        const char *esp_status = restore_booted_esp(SystemTable, ImageHandle);
        const EFI_STATUS status_rc = set_esp_status(SystemTable, esp_status);
        if (status_rc != EFI_SUCCESS) {
            print_str(SystemTable, u"ERROR: Could not record GarnetRecoverEspStatus in NVRAM.\r\n");
            rc = status_rc;
        }

        if (ascii_equal(esp_status, GARNET_ESP_STATUS_RESTORED)) {
            print_str(SystemTable, u"\r\nNext: boot macOS directly from the OpenCore Picker now.\r\n");
            print_str(SystemTable, u"      macOS will uninstall Garnet system-disk files and stay on the safe desktop.\r\n");
            print_str(SystemTable, u"      Reboot once afterward so OpenCore reloads the restored config.plist.\r\n");
        } else {
            print_str(SystemTable, u"\r\nNext: boot macOS directly from the OpenCore Picker now.\r\n");
            print_str(SystemTable, u"      macOS will uninstall Garnet system-disk files and stay on the safe desktop.\r\n");
            if (ascii_equal(esp_status, GARNET_ESP_STATUS_SKIPPED_NO_BACKUP)) {
                print_str(SystemTable, u"      No pre-Garnet baseline was found; after booting run:\r\n");
                print_str(SystemTable, u"      sudo garnetctl restore-oc --strip-only --config /Volumes/EFI/EFI/OC/config.plist\r\n");
            } else if (ascii_equal(esp_status, GARNET_ESP_STATUS_SKIPPED_VAULTED)) {
                print_str(SystemTable, u"      The vaulted ESP was not changed. To remove Garnet from OpenCore, turn the\r\n");
                print_str(SystemTable, u"      vault off or edit config.plist and generate and sign the vault again.\r\n");
            } else if (ascii_equal(esp_status, GARNET_ESP_STATUS_SKIPPED_INVALID_BACKUP)) {
                print_str(SystemTable, u"      The baseline was invalid; after booting run:\r\n");
                print_str(SystemTable, u"      sudo garnetctl restore-oc --strip-only --config /Volumes/EFI/EFI/OC/config.plist\r\n");
            } else {
                print_str(SystemTable, u"      ESP restore failed; config.plist.garnet-before-recover was preserved if available.\r\n");
                print_str(SystemTable, u"      After booting run garnetctl restore-oc on the mounted ESP.\r\n");
            }
        }
    }

    print_str(SystemTable, u"\r\nPress any key to return to OpenCore Picker...");
    (void)wait_key(SystemTable, &key);
    return rc;
}
