/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Profile store
 *
 * The profiles of an interface are in
 * HKLM\SYSTEM\CurrentControlSet\Services\WlanSvc\Profiles\{GUID}, each one is
 * a value with the profile name and the XML. The default value has the
 * names in the order of preference. Only SYSTEM and administrators can
 * read the key, the profiles may have their keys in plain text.
 *
 * Every change makes the networks of the supplicant match the profiles.
 */

#include "precomp.h"

#include <stdio.h>
#include <wchar.h>
#include <sddl.h>

#define NDEBUG
#include <debug.h>

#define STORE_KEY L"SYSTEM\\CurrentControlSet\\Services\\WlanSvc\\Profiles"
#define STORE_SDDL L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)"

typedef WCHAR PROFILE_NAME[WLAN_MAX_NAME_LENGTH];

typedef struct _PROFILE_ORDER
{
    PROFILE_NAME *pNames;
    DWORD dwCount;
} PROFILE_ORDER, *PPROFILE_ORDER;

/* Held while the store and the supplicant networks are changed. The
 * supplicant thread never takes it, the arrival of an interface syncs in
 * a work item */
static CRITICAL_SECTION StoreLock;

VOID
WlanSvcInitProfileStore(VOID)
{
    PSECURITY_DESCRIPTOR pSecurityDescriptor = NULL;
    SECURITY_ATTRIBUTES Attributes;
    HKEY hKey;

    InitializeCriticalSection(&StoreLock);

    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(STORE_SDDL, SDDL_REVISION_1, &pSecurityDescriptor, NULL))
    {
        DPRINT1("No security descriptor for the profile store %lu\n", GetLastError());
        return;
    }

    Attributes.nLength = sizeof(Attributes);
    Attributes.lpSecurityDescriptor = pSecurityDescriptor;
    Attributes.bInheritHandle = FALSE;

    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, STORE_KEY, 0, NULL, 0,
                        KEY_ALL_ACCESS, &Attributes, &hKey, NULL) == ERROR_SUCCESS)
    {
        /* The key may be older than the security */
        RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, pSecurityDescriptor);
        RegCloseKey(hKey);
    }

    LocalFree(pSecurityDescriptor);
}

static
DWORD
StoreOpenInterface(const GUID *pGuid,
                   BOOL bCreate,
                   HKEY *phKey)
{
    WCHAR szPath[ARRAYSIZE(STORE_KEY) + 40];

    _snwprintf(szPath, ARRAYSIZE(szPath),
               STORE_KEY L"\\{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
               pGuid->Data1, pGuid->Data2, pGuid->Data3,
               pGuid->Data4[0], pGuid->Data4[1], pGuid->Data4[2], pGuid->Data4[3],
               pGuid->Data4[4], pGuid->Data4[5], pGuid->Data4[6], pGuid->Data4[7]);
    szPath[ARRAYSIZE(szPath) - 1] = UNICODE_NULL;

    if (bCreate)
    {
        return RegCreateKeyExW(HKEY_LOCAL_MACHINE, szPath, 0, NULL, 0,
                               KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, phKey, NULL);
    }

    return RegOpenKeyExW(HKEY_LOCAL_MACHINE, szPath, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, phKey);
}

/* Reads a profile, free it with HeapFree */
static
DWORD
StoreReadProfile(HKEY hKey,
                 PCWSTR pszName,
                 PWSTR *ppszXml)
{
    DWORD dwSize = 0, dwType;
    DWORD dwResult;
    PWSTR pszXml;

    dwResult = RegQueryValueExW(hKey, pszName, NULL, &dwType, NULL, &dwSize);
    if (dwResult != ERROR_SUCCESS)
        return (dwResult == ERROR_FILE_NOT_FOUND) ? ERROR_NOT_FOUND : dwResult;
    if (dwType != REG_SZ)
        return ERROR_BAD_PROFILE;

    pszXml = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dwSize + sizeof(WCHAR));
    if (!pszXml)
        return ERROR_NOT_ENOUGH_MEMORY;

    dwResult = RegQueryValueExW(hKey, pszName, NULL, &dwType, (LPBYTE)pszXml, &dwSize);
    if (dwResult != ERROR_SUCCESS)
    {
        HeapFree(GetProcessHeap(), 0, pszXml);
        return dwResult;
    }

    *ppszXml = pszXml;
    return ERROR_SUCCESS;
}

static
VOID
StoreFreeProfile(PWSTR pszXml)
{
    SecureZeroMemory(pszXml, wcslen(pszXml) * sizeof(WCHAR));
    HeapFree(GetProcessHeap(), 0, pszXml);
}

static
VOID
StoreFreeOrder(PPROFILE_ORDER pOrder)
{
    if (pOrder->pNames)
        HeapFree(GetProcessHeap(), 0, pOrder->pNames);
    pOrder->pNames = NULL;
    pOrder->dwCount = 0;
}

/* Reads the order, without names which have no profile */
static
DWORD
StoreReadOrder(HKEY hKey,
               PPROFILE_ORDER pOrder)
{
    DWORD dwSize = 0, dwType, dwMax;
    PWSTR pszList, pszName;
    DWORD dwResult;

    pOrder->pNames = NULL;
    pOrder->dwCount = 0;

    dwResult = RegQueryValueExW(hKey, NULL, NULL, &dwType, NULL, &dwSize);
    if (dwResult == ERROR_FILE_NOT_FOUND || (dwResult == ERROR_SUCCESS && dwType != REG_MULTI_SZ))
        dwSize = 0;
    else if (dwResult != ERROR_SUCCESS)
        return dwResult;

    pszList = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dwSize + 2 * sizeof(WCHAR));
    if (!pszList)
        return ERROR_NOT_ENOUGH_MEMORY;

    if (dwSize && RegQueryValueExW(hKey, NULL, NULL, &dwType, (LPBYTE)pszList, &dwSize) != ERROR_SUCCESS)
        pszList[0] = UNICODE_NULL;

    /* One more for StoreSetProfile */
    dwMax = dwSize / sizeof(WCHAR) + 1;
    pOrder->pNames = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dwMax * sizeof(PROFILE_NAME));
    if (!pOrder->pNames)
    {
        HeapFree(GetProcessHeap(), 0, pszList);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    for (pszName = pszList; *pszName && pOrder->dwCount < dwMax - 1; pszName += wcslen(pszName) + 1)
    {
        if (wcslen(pszName) >= WLAN_MAX_NAME_LENGTH ||
            RegQueryValueExW(hKey, pszName, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
        {
            continue;
        }

        wcscpy(pOrder->pNames[pOrder->dwCount++], pszName);
    }

    HeapFree(GetProcessHeap(), 0, pszList);
    return ERROR_SUCCESS;
}

static
DWORD
StoreWriteOrder(HKEY hKey,
                const PROFILE_ORDER *pOrder)
{
    PWSTR pszList, pszOut;
    DWORD dwSize = sizeof(WCHAR), i;
    DWORD dwResult;

    for (i = 0; i < pOrder->dwCount; i++)
        dwSize += (DWORD)(wcslen(pOrder->pNames[i]) + 1) * sizeof(WCHAR);

    pszList = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, dwSize + sizeof(WCHAR));
    if (!pszList)
        return ERROR_NOT_ENOUGH_MEMORY;

    for (i = 0, pszOut = pszList; i < pOrder->dwCount; i++)
    {
        wcscpy(pszOut, pOrder->pNames[i]);
        pszOut += wcslen(pszOut) + 1;
    }

    dwResult = RegSetValueExW(hKey, NULL, 0, REG_MULTI_SZ, (LPBYTE)pszList, dwSize);
    HeapFree(GetProcessHeap(), 0, pszList);
    return dwResult;
}

/* Profile names are case insensitive as on Windows */
static
LONG
StoreFindName(const PROFILE_ORDER *pOrder,
              PCWSTR pszName)
{
    DWORD i;

    for (i = 0; i < pOrder->dwCount; i++)
    {
        if (_wcsicmp(pOrder->pNames[i], pszName) == 0)
            return (LONG)i;
    }

    return -1;
}

static
DWORD
StoreGetProfilesLocked(const GUID *pGuid,
                       PWLANSUP_PROFILE *ppProfiles,
                       PDWORD pdwCount)
{
    PWLANSUP_PROFILE pProfiles;
    PROFILE_ORDER Order;
    PWSTR pszXml;
    DWORD dwResult, dwCount = 0, i;
    HKEY hKey;

    *ppProfiles = NULL;
    *pdwCount = 0;

    dwResult = StoreOpenInterface(pGuid, FALSE, &hKey);
    if (dwResult == ERROR_FILE_NOT_FOUND)
    {
        /* No profiles yet */
        return ERROR_SUCCESS;
    }
    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    dwResult = StoreReadOrder(hKey, &Order);
    if (dwResult != ERROR_SUCCESS)
    {
        RegCloseKey(hKey);
        return dwResult;
    }

    pProfiles = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max(Order.dwCount, 1) * sizeof(WLANSUP_PROFILE));
    if (!pProfiles)
    {
        StoreFreeOrder(&Order);
        RegCloseKey(hKey);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    for (i = 0; i < Order.dwCount; i++)
    {
        if (StoreReadProfile(hKey, Order.pNames[i], &pszXml) != ERROR_SUCCESS)
            continue;

        /* Profiles which no longer parse are skipped */
        ZeroMemory(&pProfiles[dwCount], sizeof(pProfiles[dwCount]));
        if (WlanSvcParseProfileXml(pszXml, &pProfiles[dwCount].Connect) == ERROR_SUCCESS)
        {
            pProfiles[dwCount].bAutoConnect = WlanSvcIsAutoConnectProfile(pszXml);
            lstrcpynW(pProfiles[dwCount].Connect.ProfileName, Order.pNames[i],
                      ARRAYSIZE(pProfiles[dwCount].Connect.ProfileName));
            dwCount++;
        }
        else
        {
            DPRINT1("Profile %S is not usable\n", Order.pNames[i]);
        }

        StoreFreeProfile(pszXml);
    }

    StoreFreeOrder(&Order);
    RegCloseKey(hKey);

    *ppProfiles = pProfiles;
    *pdwCount = dwCount;
    return ERROR_SUCCESS;
}

static
VOID
StoreFreeProfiles(PWLANSUP_PROFILE pProfiles,
                  DWORD dwCount)
{
    if (!pProfiles)
        return;

    SecureZeroMemory(pProfiles, dwCount * sizeof(WLANSUP_PROFILE));
    HeapFree(GetProcessHeap(), 0, pProfiles);
}

static
DWORD
StoreSyncLocked(const GUID *pGuid)
{
    PWLANSUP_PROFILE pProfiles;
    DWORD dwCount, dwResult;

    dwResult = StoreGetProfilesLocked(pGuid, &pProfiles, &dwCount);
    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    /* ERROR_NOT_FOUND: the adapter is not there, the store is still right */
    dwResult = WlanSupSetProfiles(pGuid, pProfiles, dwCount);
    StoreFreeProfiles(pProfiles, dwCount);

    return (dwResult == ERROR_NOT_FOUND) ? ERROR_SUCCESS : dwResult;
}

DWORD
WlanSvcSyncProfiles(const GUID *pInterfaceGuid)
{
    DWORD dwResult;

    EnterCriticalSection(&StoreLock);
    dwResult = StoreSyncLocked(pInterfaceGuid);
    LeaveCriticalSection(&StoreLock);

    return dwResult;
}

/* The profiles in the order of preference, for the network list */
DWORD
WlanSvcStoreGetProfiles(const GUID *pInterfaceGuid,
                        PWLANSUP_PROFILE *ppProfiles,
                        PDWORD pdwCount)
{
    DWORD dwResult;

    EnterCriticalSection(&StoreLock);
    dwResult = StoreGetProfilesLocked(pInterfaceGuid, ppProfiles, pdwCount);
    LeaveCriticalSection(&StoreLock);

    return dwResult;
}

static
VOID
StoreProfileChanged(const GUID *pGuid)
{
    WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_ACM,
                            wlan_notification_acm_profile_change,
                            pGuid, NULL, 0);
}

DWORD
WlanSvcStoreSetProfile(const GUID *pInterfaceGuid,
                       PCWSTR pszXml,
                       BOOL bOverwrite,
                       PDWORD pdwReasonCode)
{
    WLANSUP_CONNECT Connect;
    PROFILE_NAME Name;
    PROFILE_ORDER Order;
    DWORD dwResult;
    LONG Index;
    HKEY hKey;

    *pdwReasonCode = WLAN_REASON_CODE_SUCCESS;

    if (!WlanSvcGetProfileName(pszXml, Name, ARRAYSIZE(Name)))
    {
        *pdwReasonCode = WLAN_REASON_CODE_INVALID_PROFILE_NAME;
        return ERROR_BAD_PROFILE;
    }

    /* Only profiles the supplicant can use are stored */
    ZeroMemory(&Connect, sizeof(Connect));
    dwResult = WlanSvcParseProfileXml(pszXml, &Connect);
    SecureZeroMemory(&Connect, sizeof(Connect));
    if (dwResult != ERROR_SUCCESS)
    {
        *pdwReasonCode = (dwResult == ERROR_NOT_SUPPORTED) ?
                         WLAN_REASON_CODE_PROFILE_NOT_COMPATIBLE :
                         WLAN_REASON_CODE_INVALID_PROFILE_SCHEMA;
        return ERROR_BAD_PROFILE;
    }

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, TRUE, &hKey);
    if (dwResult != ERROR_SUCCESS)
        goto Done;

    dwResult = StoreReadOrder(hKey, &Order);
    if (dwResult != ERROR_SUCCESS)
    {
        RegCloseKey(hKey);
        goto Done;
    }

    Index = StoreFindName(&Order, Name);
    if (Index >= 0 && !bOverwrite)
    {
        dwResult = ERROR_ALREADY_EXISTS;
    }
    else
    {
        /* The name may have changed its case */
        if (Index >= 0 && wcscmp(Order.pNames[Index], Name) != 0)
            RegDeleteValueW(hKey, Order.pNames[Index]);

        dwResult = RegSetValueExW(hKey, Name, 0, REG_SZ, (const BYTE *)pszXml,
                                  (DWORD)(wcslen(pszXml) + 1) * sizeof(WCHAR));
        if (dwResult == ERROR_SUCCESS)
        {
            /* New profiles come last */
            if (Index < 0)
                Index = (LONG)Order.dwCount++;
            wcscpy(Order.pNames[Index], Name);
            dwResult = StoreWriteOrder(hKey, &Order);
        }
    }

    StoreFreeOrder(&Order);
    RegCloseKey(hKey);

    if (dwResult == ERROR_SUCCESS)
        StoreSyncLocked(pInterfaceGuid);

Done:
    LeaveCriticalSection(&StoreLock);

    if (dwResult == ERROR_SUCCESS)
        StoreProfileChanged(pInterfaceGuid);
    return dwResult;
}

DWORD
WlanSvcStoreGetProfile(const GUID *pInterfaceGuid,
                       PCWSTR pszName,
                       BOOL bPlainTextKey,
                       PWSTR *ppszXml)
{
    PROFILE_ORDER Order;
    PWSTR pszXml = NULL;
    DWORD dwResult;
    LONG Index;
    HKEY hKey;

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, FALSE, &hKey);
    if (dwResult == ERROR_SUCCESS)
    {
        dwResult = StoreReadOrder(hKey, &Order);
        if (dwResult == ERROR_SUCCESS)
        {
            Index = StoreFindName(&Order, pszName);
            dwResult = (Index < 0) ? ERROR_NOT_FOUND : StoreReadProfile(hKey, Order.pNames[Index], &pszXml);
            StoreFreeOrder(&Order);
        }
        RegCloseKey(hKey);
    }
    else if (dwResult == ERROR_FILE_NOT_FOUND)
    {
        dwResult = ERROR_NOT_FOUND;
    }

    LeaveCriticalSection(&StoreLock);

    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    /* Allocated with HeapAlloc like midl_user_allocate */
    *ppszXml = WlanSvcProfileXmlForClient(pszXml, bPlainTextKey);
    StoreFreeProfile(pszXml);

    return *ppszXml ? ERROR_SUCCESS : ERROR_BAD_PROFILE;
}

DWORD
WlanSvcStoreDeleteProfile(const GUID *pInterfaceGuid,
                          PCWSTR pszName)
{
    PROFILE_ORDER Order;
    DWORD dwResult;
    LONG Index;
    HKEY hKey;

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, FALSE, &hKey);
    if (dwResult == ERROR_FILE_NOT_FOUND)
        dwResult = ERROR_NOT_FOUND;
    if (dwResult != ERROR_SUCCESS)
        goto Done;

    dwResult = StoreReadOrder(hKey, &Order);
    if (dwResult == ERROR_SUCCESS)
    {
        Index = StoreFindName(&Order, pszName);
        if (Index < 0)
        {
            dwResult = ERROR_NOT_FOUND;
        }
        else
        {
            RegDeleteValueW(hKey, Order.pNames[Index]);
            MoveMemory(&Order.pNames[Index], &Order.pNames[Index + 1],
                       (Order.dwCount - Index - 1) * sizeof(PROFILE_NAME));
            Order.dwCount--;
            dwResult = StoreWriteOrder(hKey, &Order);
        }
        StoreFreeOrder(&Order);
    }
    RegCloseKey(hKey);

    if (dwResult == ERROR_SUCCESS)
        StoreSyncLocked(pInterfaceGuid);

Done:
    LeaveCriticalSection(&StoreLock);

    if (dwResult == ERROR_SUCCESS)
        StoreProfileChanged(pInterfaceGuid);
    return dwResult;
}

DWORD
WlanSvcStoreRenameProfile(const GUID *pInterfaceGuid,
                          PCWSTR pszOldName,
                          PCWSTR pszNewName)
{
    WCHAR Names[2 * WLAN_MAX_NAME_LENGTH];
    PROFILE_ORDER Order;
    PWSTR pszXml, pszNewXml;
    DWORD dwResult;
    LONG Index, NewIndex;
    HKEY hKey;

    if (!WlanSvcIsValidProfileName(pszNewName))
        return ERROR_INVALID_PARAMETER;

    Names[0] = Names[1] = UNICODE_NULL;

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, FALSE, &hKey);
    if (dwResult == ERROR_FILE_NOT_FOUND)
        dwResult = ERROR_NOT_FOUND;
    if (dwResult != ERROR_SUCCESS)
        goto Done;

    dwResult = StoreReadOrder(hKey, &Order);
    if (dwResult != ERROR_SUCCESS)
    {
        RegCloseKey(hKey);
        goto Done;
    }

    Index = StoreFindName(&Order, pszOldName);
    NewIndex = StoreFindName(&Order, pszNewName);
    if (Index < 0)
    {
        dwResult = ERROR_NOT_FOUND;
    }
    else if (NewIndex >= 0 && NewIndex != Index)
    {
        dwResult = ERROR_ALREADY_EXISTS;
    }
    else
    {
        dwResult = StoreReadProfile(hKey, Order.pNames[Index], &pszXml);
        if (dwResult == ERROR_SUCCESS)
        {
            /* The name is in the XML too */
            pszNewXml = WlanSvcSetProfileName(pszXml, pszNewName);
            StoreFreeProfile(pszXml);

            if (!pszNewXml)
            {
                dwResult = ERROR_BAD_PROFILE;
            }
            else
            {
                dwResult = RegSetValueExW(hKey, pszNewName, 0, REG_SZ, (const BYTE *)pszNewXml,
                                          (DWORD)(wcslen(pszNewXml) + 1) * sizeof(WCHAR));
                StoreFreeProfile(pszNewXml);

                if (dwResult == ERROR_SUCCESS)
                {
                    if (wcscmp(Order.pNames[Index], pszNewName) != 0)
                        RegDeleteValueW(hKey, Order.pNames[Index]);

                    wcscpy(Names, Order.pNames[Index]);
                    wcscpy(Names + wcslen(Names) + 1, pszNewName);

                    wcscpy(Order.pNames[Index], pszNewName);
                    dwResult = StoreWriteOrder(hKey, &Order);
                }
            }
        }
    }

    StoreFreeOrder(&Order);
    RegCloseKey(hKey);

    if (dwResult == ERROR_SUCCESS)
        StoreSyncLocked(pInterfaceGuid);

Done:
    LeaveCriticalSection(&StoreLock);

    if (dwResult == ERROR_SUCCESS)
    {
        /* The old name and the new name */
        WlanSvcPostNotification(WLAN_NOTIFICATION_SOURCE_ACM,
                                wlan_notification_acm_profile_name_change,
                                pInterfaceGuid,
                                Names,
                                (DWORD)(wcslen(Names) + 1 + wcslen(Names + wcslen(Names) + 1) + 1) * sizeof(WCHAR));
    }
    return dwResult;
}

DWORD
WlanSvcStoreSetPosition(const GUID *pInterfaceGuid,
                        PCWSTR pszName,
                        DWORD dwPosition)
{
    PROFILE_NAME Name;
    PROFILE_ORDER Order;
    DWORD dwResult;
    LONG Index;
    HKEY hKey;

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, FALSE, &hKey);
    if (dwResult == ERROR_FILE_NOT_FOUND)
        dwResult = ERROR_NOT_FOUND;
    if (dwResult != ERROR_SUCCESS)
        goto Done;

    dwResult = StoreReadOrder(hKey, &Order);
    if (dwResult == ERROR_SUCCESS)
    {
        Index = StoreFindName(&Order, pszName);
        if (Index < 0)
        {
            dwResult = ERROR_NOT_FOUND;
        }
        else if (dwPosition >= Order.dwCount)
        {
            dwResult = ERROR_INVALID_PARAMETER;
        }
        else
        {
            wcscpy(Name, Order.pNames[Index]);
            MoveMemory(&Order.pNames[Index], &Order.pNames[Index + 1],
                       (Order.dwCount - Index - 1) * sizeof(PROFILE_NAME));
            MoveMemory(&Order.pNames[dwPosition + 1], &Order.pNames[dwPosition],
                       (Order.dwCount - dwPosition - 1) * sizeof(PROFILE_NAME));
            wcscpy(Order.pNames[dwPosition], Name);
            dwResult = StoreWriteOrder(hKey, &Order);
        }
        StoreFreeOrder(&Order);
    }
    RegCloseKey(hKey);

    if (dwResult == ERROR_SUCCESS)
        StoreSyncLocked(pInterfaceGuid);

Done:
    LeaveCriticalSection(&StoreLock);

    if (dwResult == ERROR_SUCCESS)
        StoreProfileChanged(pInterfaceGuid);
    return dwResult;
}

/* The listed profiles come first in that order, the others after them */
DWORD
WlanSvcStoreSetList(const GUID *pInterfaceGuid,
                    DWORD dwCount,
                    PCWSTR *ppszNames)
{
    PROFILE_ORDER Order, NewOrder;
    PBOOL pUsed = NULL;
    DWORD dwResult, i;
    LONG Index;
    HKEY hKey;

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, FALSE, &hKey);
    if (dwResult == ERROR_FILE_NOT_FOUND)
        dwResult = ERROR_NOT_FOUND;
    if (dwResult != ERROR_SUCCESS)
        goto Done;

    dwResult = StoreReadOrder(hKey, &Order);
    if (dwResult != ERROR_SUCCESS)
    {
        RegCloseKey(hKey);
        goto Done;
    }

    NewOrder.dwCount = 0;
    NewOrder.pNames = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max(Order.dwCount, 1) * sizeof(PROFILE_NAME));
    pUsed = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max(Order.dwCount, 1) * sizeof(BOOL));
    if (!NewOrder.pNames || !pUsed)
    {
        dwResult = ERROR_NOT_ENOUGH_MEMORY;
        goto Cleanup;
    }

    for (i = 0; i < dwCount; i++)
    {
        Index = ppszNames[i] ? StoreFindName(&Order, ppszNames[i]) : -1;
        if (Index < 0)
        {
            dwResult = ERROR_NOT_FOUND;
            goto Cleanup;
        }
        if (pUsed[Index])
        {
            dwResult = ERROR_INVALID_PARAMETER;
            goto Cleanup;
        }
        pUsed[Index] = TRUE;
        wcscpy(NewOrder.pNames[NewOrder.dwCount++], Order.pNames[Index]);
    }

    for (i = 0; i < Order.dwCount; i++)
    {
        if (!pUsed[i])
            wcscpy(NewOrder.pNames[NewOrder.dwCount++], Order.pNames[i]);
    }

    dwResult = StoreWriteOrder(hKey, &NewOrder);

Cleanup:
    if (pUsed)
        HeapFree(GetProcessHeap(), 0, pUsed);
    StoreFreeOrder(&NewOrder);
    StoreFreeOrder(&Order);
    RegCloseKey(hKey);

    if (dwResult == ERROR_SUCCESS)
        StoreSyncLocked(pInterfaceGuid);

Done:
    LeaveCriticalSection(&StoreLock);

    if (dwResult == ERROR_SUCCESS)
        StoreProfileChanged(pInterfaceGuid);
    return dwResult;
}

DWORD
WlanSvcStoreGetList(const GUID *pInterfaceGuid,
                    PWLAN_PROFILE_INFO_LIST *ppList)
{
    PWLAN_PROFILE_INFO_LIST pList;
    PROFILE_ORDER Order = { NULL, 0 };
    DWORD dwResult, i;
    HKEY hKey;

    EnterCriticalSection(&StoreLock);

    dwResult = StoreOpenInterface(pInterfaceGuid, FALSE, &hKey);
    if (dwResult == ERROR_SUCCESS)
    {
        dwResult = StoreReadOrder(hKey, &Order);
        RegCloseKey(hKey);
    }
    else if (dwResult == ERROR_FILE_NOT_FOUND)
    {
        /* No profiles yet */
        dwResult = ERROR_SUCCESS;
    }

    LeaveCriticalSection(&StoreLock);

    if (dwResult != ERROR_SUCCESS)
        return dwResult;

    pList = midl_user_allocate(FIELD_OFFSET(WLAN_PROFILE_INFO_LIST, ProfileInfo[max(Order.dwCount, 1)]));
    if (!pList)
    {
        StoreFreeOrder(&Order);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    pList->dwNumberOfItems = Order.dwCount;
    pList->dwIndex = 0;
    for (i = 0; i < Order.dwCount; i++)
    {
        /* All user profiles, no flags */
        wcscpy(pList->ProfileInfo[i].strProfileName, Order.pNames[i]);
        pList->ProfileInfo[i].dwFlags = 0;
    }

    StoreFreeOrder(&Order);
    *ppList = pList;
    return ERROR_SUCCESS;
}
