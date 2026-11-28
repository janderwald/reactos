/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Access to 802.11 adapters through NDISUIO
 */

#include "precomp.h"

#include <devioctl.h>
#include <nuiouser.h>

#define NDEBUG
#include <debug.h>

/* An NDIS_WLAN_BSSID_EX without IEs, as NDIS 5.0 miniports return it */
#define BSSID_EX_MIN_LENGTH FIELD_OFFSET(NDIS_WLAN_BSSID_EX, IELength)

static
HANDLE
WlanSvcOpenNdisuio(VOID)
{
    return CreateFileW(NDISUIO_DEVICE_NAME,
                       GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL,
                       OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL,
                       NULL);
}

/* Gets the GUID out of a binding name like \DEVICE\{GUID} */
static
BOOL
WlanSvcGuidFromDeviceName(PCWSTR DeviceName,
                          ULONG Length,
                          GUID *pGuid)
{
    UNICODE_STRING GuidString;
    ULONG Index;

    for (Index = 0; Index < Length; Index++)
    {
        if (DeviceName[Index] == L'{')
            break;
    }

    if (Length - Index < 38)
        return FALSE;

    GuidString.Buffer = (PWSTR)&DeviceName[Index];
    GuidString.Length = GuidString.MaximumLength = 38 * sizeof(WCHAR);

    return NT_SUCCESS(RtlGUIDFromString(&GuidString, pGuid));
}

DWORD
WlanSvcQueryOid(HANDLE hAdapter,
                NDIS_OID Oid,
                PVOID pData,
                DWORD dwDataSize,
                PDWORD pdwWritten)
{
    PNDISUIO_QUERY_OID QueryOid;
    DWORD dwSize, dwReturned;
    DWORD dwResult = ERROR_SUCCESS;

    dwSize = FIELD_OFFSET(NDISUIO_QUERY_OID, Data) + dwDataSize;
    QueryOid = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max(dwSize, sizeof(NDISUIO_QUERY_OID)));
    if (!QueryOid)
        return ERROR_NOT_ENOUGH_MEMORY;

    QueryOid->Oid = Oid;
    if (!DeviceIoControl(hAdapter,
                         IOCTL_NDISUIO_QUERY_OID_VALUE,
                         QueryOid,
                         dwSize,
                         QueryOid,
                         dwSize,
                         &dwReturned,
                         NULL))
    {
        dwResult = GetLastError();
    }
    else
    {
        dwReturned -= min(dwReturned, FIELD_OFFSET(NDISUIO_QUERY_OID, Data));
        dwReturned = min(dwReturned, dwDataSize);
        CopyMemory(pData, QueryOid->Data, dwReturned);
        if (pdwWritten)
            *pdwWritten = dwReturned;
    }

    HeapFree(GetProcessHeap(), 0, QueryOid);
    return dwResult;
}

/* Only 802.11 adapters are WLAN interfaces */
static
BOOL
WlanSvcIsWirelessAdapter(HANDLE hAdapter)
{
    NDIS_PHYSICAL_MEDIUM Medium;
    NDIS_802_11_NETWORK_INFRASTRUCTURE Mode;
    DWORD dwWritten;

    if (WlanSvcQueryOid(hAdapter, OID_GEN_PHYSICAL_MEDIUM, &Medium, sizeof(Medium), &dwWritten) == ERROR_SUCCESS &&
        dwWritten == sizeof(Medium))
    {
        return (Medium == NdisPhysicalMediumWirelessLan);
    }

    /* Not every miniport reports its medium, any 802.11 OID tells it as well */
    return (WlanSvcQueryOid(hAdapter, OID_802_11_INFRASTRUCTURE_MODE, &Mode, sizeof(Mode), &dwWritten) == ERROR_SUCCESS);
}

/* Gets the name and GUID of the NDISUIO binding with the given index */
static
DWORD
WlanSvcQueryBinding(HANDLE hNdisuio,
                    DWORD dwIndex,
                    PNDISUIO_QUERY_BINDING QueryBinding,
                    DWORD dwBufferSize,
                    GUID *pGuid)
{
    DWORD dwReturned;
    DWORD dwResult;

    DeviceIoControl(hNdisuio, IOCTL_NDISUIO_BIND_WAIT, NULL, 0, NULL, 0, &dwReturned, NULL);

    ZeroMemory(QueryBinding, dwBufferSize);
    QueryBinding->BindingIndex = dwIndex;
    if (!DeviceIoControl(hNdisuio,
                         IOCTL_NDISUIO_QUERY_BINDING,
                         QueryBinding,
                         dwBufferSize,
                         QueryBinding,
                         dwBufferSize,
                         &dwReturned,
                         NULL))
    {
        dwResult = GetLastError();
        return (dwResult == ERROR_NO_MORE_ITEMS || dwResult == ERROR_NO_MORE_FILES) ? ERROR_NO_MORE_ITEMS : dwResult;
    }

    if (QueryBinding->DeviceNameOffset + QueryBinding->DeviceNameLength > dwBufferSize)
        return ERROR_INVALID_DATA;

    if (!WlanSvcGuidFromDeviceName((PCWSTR)((PUCHAR)QueryBinding + QueryBinding->DeviceNameOffset),
                                   QueryBinding->DeviceNameLength / sizeof(WCHAR),
                                   pGuid))
    {
        return ERROR_NOT_SUPPORTED;
    }

    return ERROR_SUCCESS;
}

/*
 * Gets the GUID of the NDISUIO binding with the given index without opening
 * the adapter. Returns ERROR_NO_MORE_ITEMS after the last binding.
 */
DWORD
WlanSvcGetAdapterGuid(DWORD dwIndex,
                      GUID *pGuid)
{
    BYTE Buffer[sizeof(NDISUIO_QUERY_BINDING) + 512 * sizeof(WCHAR)];
    HANDLE hNdisuio;
    DWORD dwResult;

    hNdisuio = WlanSvcOpenNdisuio();
    if (hNdisuio == INVALID_HANDLE_VALUE)
        return GetLastError();

    dwResult = WlanSvcQueryBinding(hNdisuio, dwIndex, (PNDISUIO_QUERY_BINDING)Buffer, sizeof(Buffer), pGuid);
    CloseHandle(hNdisuio);
    return dwResult;
}

/*
 * Opens the NDISUIO binding with the given index for 802.11 queries.
 * Returns ERROR_NO_MORE_ITEMS after the last binding, ERROR_NOT_SUPPORTED
 * for adapters that are not 802.11 and ERROR_BUSY when another NDISUIO
 * client (wpa_supplicant, wlanconf) has the adapter open.
 */
DWORD
WlanSvcOpenAdapterByIndex(DWORD dwIndex,
                          HANDLE *phAdapter,
                          GUID *pGuid)
{
    BYTE Buffer[sizeof(NDISUIO_QUERY_BINDING) + 512 * sizeof(WCHAR)];
    PNDISUIO_QUERY_BINDING QueryBinding = (PNDISUIO_QUERY_BINDING)Buffer;
    HANDLE hAdapter;
    DWORD dwReturned;
    DWORD dwResult;

    hAdapter = WlanSvcOpenNdisuio();
    if (hAdapter == INVALID_HANDLE_VALUE)
        return GetLastError();

    dwResult = WlanSvcQueryBinding(hAdapter, dwIndex, QueryBinding, sizeof(Buffer), pGuid);
    if (dwResult != ERROR_SUCCESS)
    {
        CloseHandle(hAdapter);
        return dwResult;
    }

    /* The open is exclusive, it fails while another client has the adapter */
    if (!DeviceIoControl(hAdapter,
                         IOCTL_NDISUIO_OPEN_DEVICE,
                         Buffer + QueryBinding->DeviceNameOffset,
                         QueryBinding->DeviceNameLength,
                         NULL,
                         0,
                         &dwReturned,
                         NULL))
    {
        DPRINT("Adapter %u is in use by another NDISUIO client\n", dwIndex);
        CloseHandle(hAdapter);
        return ERROR_BUSY;
    }

    if (!WlanSvcIsWirelessAdapter(hAdapter))
    {
        CloseHandle(hAdapter);
        return ERROR_NOT_SUPPORTED;
    }

    *phAdapter = hAdapter;
    return ERROR_SUCCESS;
}

VOID
WlanSvcGetAdapterDescription(HANDLE hAdapter,
                             PWSTR pszDescription,
                             DWORD cchDescription)
{
    CHAR szVendor[256];
    DWORD dwWritten = 0;

    ZeroMemory(szVendor, sizeof(szVendor));
    if (WlanSvcQueryOid(hAdapter, OID_GEN_VENDOR_DESCRIPTION, szVendor, sizeof(szVendor) - 1, &dwWritten) != ERROR_SUCCESS ||
        dwWritten == 0 ||
        !MultiByteToWideChar(CP_ACP, 0, szVendor, -1, pszDescription, cchDescription))
    {
        lstrcpynW(pszDescription, L"Wireless Network Adapter", cchDescription);
    }
    pszDescription[cchDescription - 1] = UNICODE_NULL;
}

/* Walks the entries of a BSSID list, returns NULL after the last one */
PNDIS_WLAN_BSSID_EX
WlanSvcNextBssid(PNDIS_802_11_BSSID_LIST_EX pList,
                 DWORD dwListSize,
                 PNDIS_WLAN_BSSID_EX pCurrent,
                 PULONG pIndex)
{
    PUCHAR pEnd = (PUCHAR)pList + dwListSize;
    PUCHAR pNext;

    if (pCurrent == NULL)
    {
        *pIndex = 0;
        pNext = (PUCHAR)&pList->Bssid[0];
    }
    else
    {
        (*pIndex)++;
        pNext = (PUCHAR)pCurrent + pCurrent->Length;
    }

    if (*pIndex >= pList->NumberOfItems ||
        pNext + BSSID_EX_MIN_LENGTH > pEnd)
    {
        return NULL;
    }

    pCurrent = (PNDIS_WLAN_BSSID_EX)pNext;
    if (pCurrent->Length < FIELD_OFFSET(NDIS_WLAN_BSSID_EX, SupportedRates) ||
        pNext + pCurrent->Length > pEnd)
    {
        return NULL;
    }

    return pCurrent;
}

/* Gets the variable IEs of an entry, the fixed IEs come first */
BOOL
WlanSvcGetBssidIEs(PNDIS_WLAN_BSSID_EX pBssid,
                   PNDIS_802_11_FIXED_IEs *ppFixed,
                   PUCHAR *ppIEs,
                   PULONG pIELength)
{
    if (pBssid->Length < FIELD_OFFSET(NDIS_WLAN_BSSID_EX, IEs) ||
        pBssid->IELength < sizeof(NDIS_802_11_FIXED_IEs) ||
        FIELD_OFFSET(NDIS_WLAN_BSSID_EX, IEs) + pBssid->IELength > pBssid->Length)
    {
        return FALSE;
    }

    *ppFixed = (PNDIS_802_11_FIXED_IEs)pBssid->IEs;
    *ppIEs = pBssid->IEs + sizeof(NDIS_802_11_FIXED_IEs);
    *pIELength = pBssid->IELength - sizeof(NDIS_802_11_FIXED_IEs);
    return TRUE;
}

static
BOOL
WlanSvcParseSuites(PUCHAR pData,
                   ULONG Length,
                   const UCHAR Oui[3],
                   DOT11_AUTH_ALGORITHM *pAuth,
                   DOT11_CIPHER_ALGORITHM *pCipher,
                   BOOL bRsn)
{
    ULONG Count, Index;
    BOOL bCcmp = FALSE, bPsk = FALSE, b8021X = FALSE, bSae = FALSE;

    /* Version and group cipher */
    if (Length < 2 + 4)
        return FALSE;
    pData += 2 + 4;
    Length -= 2 + 4;

    /* Pairwise ciphers */
    if (Length >= 2)
    {
        Count = pData[0] | (pData[1] << 8);
        pData += 2;
        Length -= 2;
        for (Index = 0; Index < Count && Length >= 4; Index++, pData += 4, Length -= 4)
        {
            if (memcmp(pData, Oui, 3) == 0 && pData[3] == 4)
                bCcmp = TRUE;
        }
    }

    /* Key management */
    if (Length >= 2)
    {
        Count = pData[0] | (pData[1] << 8);
        pData += 2;
        Length -= 2;
        for (Index = 0; Index < Count && Length >= 4; Index++, pData += 4, Length -= 4)
        {
            if (memcmp(pData, Oui, 3) != 0)
                continue;
            if (pData[3] == 1)
                b8021X = TRUE;
            else if (pData[3] == 2)
                bPsk = TRUE;
            else if (pData[3] == 8)
                bSae = TRUE;
        }
    }

    *pCipher = bCcmp ? DOT11_CIPHER_ALGO_CCMP : DOT11_CIPHER_ALGO_TKIP;
    if (bRsn)
    {
        if (bPsk)
            *pAuth = DOT11_AUTH_ALGO_RSNA_PSK;
        else if (b8021X)
            *pAuth = DOT11_AUTH_ALGO_RSNA;
        else if (bSae)
            *pAuth = DOT11_AUTH_ALGO_WPA3_SAE;
        else
            *pAuth = DOT11_AUTH_ALGO_RSNA_PSK;
    }
    else
    {
        *pAuth = b8021X && !bPsk ? DOT11_AUTH_ALGO_WPA : DOT11_AUTH_ALGO_WPA_PSK;
    }

    return TRUE;
}

/* Derives the security of a network from its privacy bit and RSN/WPA IEs */
VOID
WlanSvcGetBssidSecurity(PNDIS_WLAN_BSSID_EX pBssid,
                        BOOL *pbSecurityEnabled,
                        DOT11_AUTH_ALGORITHM *pAuth,
                        DOT11_CIPHER_ALGORITHM *pCipher)
{
    static const UCHAR RsnOui[3] = { 0x00, 0x0F, 0xAC };
    static const UCHAR WpaOui[3] = { 0x00, 0x50, 0xF2 };
    PNDIS_802_11_FIXED_IEs pFixed;
    PUCHAR pIEs, pWpa = NULL, pRsn = NULL;
    ULONG IELength, WpaLength = 0, RsnLength = 0;
    ULONG Offset;

    *pbSecurityEnabled = (pBssid->Privacy != 0);
    *pAuth = DOT11_AUTH_ALGO_80211_OPEN;
    *pCipher = pBssid->Privacy ? DOT11_CIPHER_ALGO_WEP : DOT11_CIPHER_ALGO_NONE;

    if (!WlanSvcGetBssidIEs(pBssid, &pFixed, &pIEs, &IELength))
        return;

    for (Offset = 0; Offset + 2 <= IELength; Offset += 2 + pIEs[Offset + 1])
    {
        UCHAR Id = pIEs[Offset];
        UCHAR Length = pIEs[Offset + 1];

        if (Offset + 2 + Length > IELength)
            break;

        if (Id == 48)
        {
            pRsn = &pIEs[Offset + 2];
            RsnLength = Length;
        }
        else if (Id == 221 && Length >= 4 &&
                 memcmp(&pIEs[Offset + 2], WpaOui, 3) == 0 && pIEs[Offset + 5] == 1)
        {
            pWpa = &pIEs[Offset + 6];
            WpaLength = Length - 4;
        }
    }

    if (pRsn && WlanSvcParseSuites(pRsn, RsnLength, RsnOui, pAuth, pCipher, TRUE))
        *pbSecurityEnabled = TRUE;
    else if (pWpa && WlanSvcParseSuites(pWpa, WpaLength, WpaOui, pAuth, pCipher, FALSE))
        *pbSecurityEnabled = TRUE;
}

DOT11_PHY_TYPE
WlanSvcGetBssidPhyType(PNDIS_WLAN_BSSID_EX pBssid)
{
    switch (pBssid->NetworkTypeInUse)
    {
        case Ndis802_11FH:
            return dot11_phy_type_fhss;
        case Ndis802_11DS:
            return dot11_phy_type_hrdsss;
        case Ndis802_11OFDM5:
            return dot11_phy_type_ofdm;
        case Ndis802_11OFDM24:
            return dot11_phy_type_erp;
        default:
            return dot11_phy_type_unknown;
    }
}

/* Maps the RSSI to 0..100 like Windows: -100 dBm or less is 0, -50 dBm or more is 100 */
WLAN_SIGNAL_QUALITY
WlanSvcRssiToQuality(LONG lRssi)
{
    if (lRssi <= -100)
        return 0;
    if (lRssi >= -50)
        return 100;
    return (WLAN_SIGNAL_QUALITY)(2 * (lRssi + 100));
}
