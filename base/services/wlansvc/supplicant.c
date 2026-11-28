/*
 * PROJECT:     ReactOS WLAN Service
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     wpa_supplicant running inside the service
 *
 * The supplicant is single threaded. Its event loop runs in a thread of its
 * own, the RPC threads hand their requests to it through an event and wait
 * until it has run them. Every 802.11 adapter NDISUIO binds is added as a
 * supplicant interface, so the service gets the scan results, the state and
 * the connections from the supplicant instead of opening the adapters itself.
 */

/* The supplicant headers come first, they include winsock2.h */
#include "includes.h"
#include <winsock2.h>
#include <ntddndis.h>

#include "common.h"
#include "eloop.h"
#include "common/ieee802_11_defs.h"
#include "config.h"
#include "wpa_supplicant_i.h"
#include "bss.h"
#include "ctrl_iface.h"
#include "notify.h"

#include "supplicant.h"

#define NDEBUG
#include <debug.h>

/* ndis.c */
DWORD WlanSvcGetAdapterGuid(DWORD dwIndex, GUID *pGuid);
DWORD WlanSvcOpenAdapterByIndex(DWORD dwIndex, HANDLE *phAdapter, GUID *pGuid);
VOID WlanSvcGetAdapterDescription(HANDLE hAdapter, PWSTR pszDescription, DWORD cchDescription);

/* Bindings appear late during boot and with plugged in adapters */
#define SUP_ADAPTER_POLL_SECONDS 10

/* Only SYSTEM and administrators may use the control pipes (wpa_cli) */
#define SUP_CTRL_INTERFACE "SDDL=D:(A;;GA;;;SY)(A;;GA;;;BA)"

#define SUP_DEFAULT_CONFIG_FILE L"%SystemRoot%\\system32\\wpa_supplicant.conf"

/* The network of a profile of the profile store */
typedef struct _SUP_PROFILE_NETWORK
{
    int Id;
    WLANSUP_PROFILE Profile;
} SUP_PROFILE_NETWORK, *PSUP_PROFILE_NETWORK;

typedef struct _SUP_SAVED_NETWORK
{
    int Id;
    int Disabled;
} SUP_SAVED_NETWORK, *PSUP_SAVED_NETWORK;

typedef struct _SUP_IFACE
{
    struct _SUP_IFACE *Next;
    GUID Guid;
    WCHAR Description[256];
    /* NULL for bindings which are not 802.11 */
    struct wpa_supplicant *wpa_s;
    /* Network added by WlanSupConnect, -1 if none */
    int TempNetworkId;
    WCHAR TempProfileName[WLANSUP_MAX_NAME_LENGTH];
    PSUP_PROFILE_NETWORK pProfiles;
    DWORD dwProfiles;
    /* WlanConnect chose the network. SELECT_NETWORK disables all others,
     * their state is saved and comes back when the connection ends */
    BOOL bManualSelect;
    PSUP_SAVED_NETWORK pSaved;
    DWORD dwSaved;
    /* State of the connection for the notifications */
    BOOL bAttempt;
    BOOL bConnected;
    BOOL bRequestedDisconnect;
    WLANSUP_EVENT_DATA Network;
} SUP_IFACE, *PSUP_IFACE;

typedef DWORD (*PSUP_ROUTINE)(PVOID Context);

/* Only used in the supplicant thread */
static struct wpa_global *SupGlobal;
static PSUP_IFACE SupIfaces;
static CHAR SupConfigFile[MAX_PATH];

static DWORD SupThreadId;
static HANDLE SupThread;
static HANDLE SupRequestEvent;
static HANDLE SupDoneEvent;
static HANDLE SupReadyEvent;
static CRITICAL_SECTION SupRequestLock;
static PSUP_ROUTINE SupRequestRoutine;
static PVOID SupRequestContext;
static DWORD SupRequestResult;
static DWORD SupStartResult;

/* SUPPLICANT THREAD *********************************************************/

static
VOID
SupPostEvent(PSUP_IFACE Iface,
             WLANSUP_EVENT Event,
             BOOL bFlag);

static
PSUP_IFACE
SupFindIface(const GUID *pGuid)
{
    PSUP_IFACE Iface;

    for (Iface = SupIfaces; Iface; Iface = Iface->Next)
    {
        if (IsEqualGUID(&Iface->Guid, pGuid))
            return Iface;
    }

    return NULL;
}

static
struct wpa_supplicant *
SupFindSupplicant(const GUID *pGuid)
{
    PSUP_IFACE Iface = SupFindIface(pGuid);

    return Iface ? Iface->wpa_s : NULL;
}

static
PSUP_IFACE
SupNewIface(const GUID *pGuid)
{
    PSUP_IFACE Iface;

    Iface = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*Iface));
    if (!Iface)
        return NULL;

    Iface->Guid = *pGuid;
    Iface->TempNetworkId = -1;
    Iface->Next = SupIfaces;
    SupIfaces = Iface;
    return Iface;
}

static
VOID
SupAddSupplicant(const GUID *pGuid,
                 PCWSTR pszDescription)
{
    struct wpa_interface iface;
    struct wpa_supplicant *wpa_s;
    PSUP_IFACE Iface;
    char ifname[40];

    /* driver_ndis opens \DEVICE\<ifname> */
    os_snprintf(ifname, sizeof(ifname),
                "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                pGuid->Data1, pGuid->Data2, pGuid->Data3,
                pGuid->Data4[0], pGuid->Data4[1], pGuid->Data4[2], pGuid->Data4[3],
                pGuid->Data4[4], pGuid->Data4[5], pGuid->Data4[6], pGuid->Data4[7]);

    os_memset(&iface, 0, sizeof(iface));
    iface.ifname = ifname;
    iface.driver = "ndis";
    iface.confname = SupConfigFile[0] ? SupConfigFile : NULL;
    iface.ctrl_interface = SUP_CTRL_INTERFACE;

    wpa_s = wpa_supplicant_add_iface(SupGlobal, &iface, NULL);
    if (!wpa_s)
    {
        /* The control pipe is not needed to run the interface */
        DPRINT1("Adding %s with a control pipe failed\n", ifname);
        iface.ctrl_interface = NULL;
        wpa_s = wpa_supplicant_add_iface(SupGlobal, &iface, NULL);
    }
    if (!wpa_s)
    {
        DPRINT1("wpa_supplicant cannot use %s\n", ifname);
        return;
    }

    Iface = SupNewIface(pGuid);
    if (!Iface)
    {
        wpa_supplicant_remove_iface(SupGlobal, wpa_s, 0);
        return;
    }

    Iface->wpa_s = wpa_s;
    lstrcpynW(Iface->Description, pszDescription, ARRAYSIZE(Iface->Description));
    DPRINT("Added %s (%S)\n", ifname, pszDescription);

    /* wlansvc adds the networks of the profiles then */
    SupPostEvent(Iface, WlanSupEventInterfaceArrival, FALSE);
}

/* Adds the 802.11 adapters NDISUIO has bound since the last call */
static
VOID
SupProbeAdapters(VOID)
{
    WCHAR szDescription[256];
    DWORD dwIndex, dwResult;
    HANDLE hAdapter;
    GUID Guid;

    for (dwIndex = 0; ; dwIndex++)
    {
        dwResult = WlanSvcGetAdapterGuid(dwIndex, &Guid);
        if (dwResult == ERROR_NO_MORE_ITEMS)
            break;

        if (dwResult != ERROR_SUCCESS || SupFindIface(&Guid))
            continue;

        dwResult = WlanSvcOpenAdapterByIndex(dwIndex, &hAdapter, &Guid);
        if (dwResult == ERROR_NOT_SUPPORTED)
        {
            /* Not 802.11, do not open it again */
            SupNewIface(&Guid);
            continue;
        }

        /* ERROR_BUSY: wlanconf or wpa_supplicant.exe has it, try later */
        if (dwResult != ERROR_SUCCESS || SupFindIface(&Guid))
        {
            if (dwResult == ERROR_SUCCESS)
                CloseHandle(hAdapter);
            continue;
        }

        WlanSvcGetAdapterDescription(hAdapter, szDescription, ARRAYSIZE(szDescription));

        /* The supplicant opens the adapter itself, the open is exclusive */
        CloseHandle(hAdapter);

        SupAddSupplicant(&Guid, szDescription);
    }
}

static
void
SupProbeTimeout(void *eloop_ctx,
                void *timeout_ctx)
{
    SupProbeAdapters();
    eloop_register_timeout(SUP_ADAPTER_POLL_SECONDS, 0, SupProbeTimeout, NULL, NULL);
}

static
void
SupRequestHandler(void *eloop_ctx,
                  void *user_ctx)
{
    SupRequestResult = SupRequestRoutine(SupRequestContext);
    SetEvent(SupDoneEvent);
}

static
DWORD
SupTerminateRoutine(PVOID Context)
{
    eloop_terminate();
    return ERROR_SUCCESS;
}

/*
 * Runs a control interface command as wpa_cli would send it. The reply is
 * copied to pszReply, returns FALSE when the supplicant answered FAIL.
 */
static
BOOL
SupCommand(struct wpa_supplicant *wpa_s,
           char *pszReply,
           size_t cchReply,
           const char *pszFormat,
           ...)
{
    char szCommand[256];
    char szDummy[16];
    char *pReply;
    size_t ReplyLength = 0;
    va_list Args;
    int Length;

    if (!pszReply)
    {
        pszReply = szDummy;
        cchReply = sizeof(szDummy);
    }
    pszReply[0] = '\0';

    va_start(Args, pszFormat);
    Length = vsnprintf(szCommand, sizeof(szCommand), pszFormat, Args);
    va_end(Args);
    if (Length < 0 || (size_t)Length >= sizeof(szCommand))
        return FALSE;

    pReply = wpa_supplicant_ctrl_iface_process(wpa_s, szCommand, &ReplyLength);
    if (!pReply)
        return FALSE;

    if (ReplyLength >= cchReply)
        ReplyLength = cchReply - 1;
    os_memcpy(pszReply, pReply, ReplyLength);
    pszReply[ReplyLength] = '\0';
    os_free(pReply);

    return (os_strncmp(pszReply, "FAIL", 4) != 0);
}

static
WLANSUP_STATE
SupGetState(struct wpa_supplicant *wpa_s)
{
    switch (wpa_s->wpa_state)
    {
        case WPA_INTERFACE_DISABLED:
            return WlanSupStateNotReady;
        case WPA_SCANNING:
            return WlanSupStateDiscovering;
        case WPA_AUTHENTICATING:
        case WPA_ASSOCIATING:
            return WlanSupStateAssociating;
        case WPA_ASSOCIATED:
        case WPA_4WAY_HANDSHAKE:
        case WPA_GROUP_HANDSHAKE:
            return WlanSupStateAuthenticating;
        case WPA_COMPLETED:
            return WlanSupStateConnected;
        default:
            return WlanSupStateDisconnected;
    }
}

static
PSUP_IFACE
SupFindIfaceBySupplicant(struct wpa_supplicant *wpa_s)
{
    PSUP_IFACE Iface;

    for (Iface = SupIfaces; Iface; Iface = Iface->Next)
    {
        if (Iface->wpa_s == wpa_s)
            return Iface;
    }

    return NULL;
}

static
PSUP_PROFILE_NETWORK
SupFindProfileNetwork(PSUP_IFACE Iface,
                      int Id)
{
    DWORD i;

    for (i = 0; i < Iface->dwProfiles; i++)
    {
        if (Iface->pProfiles[i].Id == Id)
            return &Iface->pProfiles[i];
    }

    return NULL;
}

/* Remembers the network of the connection, the supplicant forgets it
 * before it reports the disconnection */
static
VOID
SupUpdateNetwork(PSUP_IFACE Iface,
                 struct wpa_ssid *ssid)
{
    PWLANSUP_EVENT_DATA pNetwork = &Iface->Network;
    PSUP_PROFILE_NETWORK pProfile;

    ZeroMemory(pNetwork, sizeof(*pNetwork));
    pNetwork->SsidLength = (ULONG)min(ssid->ssid_len, sizeof(pNetwork->Ssid));
    if (ssid->ssid)
        os_memcpy(pNetwork->Ssid, ssid->ssid, pNetwork->SsidLength);
    pNetwork->bAdhoc = (ssid->mode == WPAS_MODE_IBSS);
    pNetwork->bSecurityEnabled = (ssid->key_mgmt != WPA_KEY_MGMT_NONE);
#ifdef CONFIG_WEP
    if (ssid->wep_key_len[ssid->wep_tx_keyidx])
        pNetwork->bSecurityEnabled = TRUE;
#endif
    pNetwork->Origin = Iface->bManualSelect ? WlanSupOriginProfile : WlanSupOriginAuto;

    if (ssid->id == Iface->TempNetworkId)
    {
        pNetwork->Origin = WlanSupOriginTemporary;
        lstrcpynW(pNetwork->ProfileName, Iface->TempProfileName, ARRAYSIZE(pNetwork->ProfileName));
        return;
    }

    pProfile = SupFindProfileNetwork(Iface, ssid->id);
    if (pProfile)
    {
        lstrcpynW(pNetwork->ProfileName, pProfile->Profile.Connect.ProfileName, ARRAYSIZE(pNetwork->ProfileName));
    }
    else if (ssid->id_str)
    {
        /* A network of the configuration file */
        if (!MultiByteToWideChar(CP_UTF8, 0, ssid->id_str, -1, pNetwork->ProfileName, ARRAYSIZE(pNetwork->ProfileName)))
            pNetwork->ProfileName[0] = UNICODE_NULL;
        pNetwork->ProfileName[ARRAYSIZE(pNetwork->ProfileName) - 1] = UNICODE_NULL;
    }
}

static
VOID
SupPostEvent(PSUP_IFACE Iface,
             WLANSUP_EVENT Event,
             BOOL bFlag)
{
    WLANSUP_EVENT_DATA Data = Iface->Network;

    Data.Event = Event;
    Data.Guid = Iface->Guid;
    if (Iface->wpa_s)
    {
        os_memcpy(Data.Bssid,
                  is_zero_ether_addr(Iface->wpa_s->bssid) ? Iface->wpa_s->pending_bssid : Iface->wpa_s->bssid,
                  ETH_ALEN);
    }

    if (Event == WlanSupEventConnectionFail)
        Data.bSecurityFailure = bFlag;
    else if (Event == WlanSupEventDisconnected)
        Data.bRequested = bFlag;

    WlanSvcSupplicantEvent(&Data);
}

/* Gives the networks the state they had before WlanConnect */
static
VOID
SupRestoreAutoConnect(PSUP_IFACE Iface)
{
    struct wpa_supplicant *wpa_s = Iface->wpa_s;
    struct wpa_ssid *ssid;
    DWORD i;

    if (!Iface->bManualSelect)
        return;
    Iface->bManualSelect = FALSE;

    for (i = 0; i < Iface->dwSaved; i++)
    {
        ssid = wpa_config_get_network(wpa_s->conf, Iface->pSaved[i].Id);
        /* 2: a persistent P2P group, not a network */
        if (!ssid || ssid == wpa_s->current_ssid || Iface->pSaved[i].Disabled == 2)
            continue;

        SupCommand(wpa_s, NULL, 0,
                   Iface->pSaved[i].Disabled ? "DISABLE_NETWORK %d" : "ENABLE_NETWORK %d",
                   Iface->pSaved[i].Id);
    }

    /* A temporary profile is used for one connection */
    ssid = wpa_config_get_network(wpa_s->conf, Iface->TempNetworkId);
    if (ssid && ssid != wpa_s->current_ssid)
        SupCommand(wpa_s, NULL, 0, "DISABLE_NETWORK %d", Iface->TempNetworkId);

    if (Iface->pSaved)
        HeapFree(GetProcessHeap(), 0, Iface->pSaved);
    Iface->pSaved = NULL;
    Iface->dwSaved = 0;
}

static
void
SupRestoreTimeout(void *eloop_ctx,
                  void *timeout_ctx)
{
    SupRestoreAutoConnect(eloop_ctx);
}

/* Selects a network for WlanConnect, saves the state of the others first */
static
DWORD
SupSelectNetwork(PSUP_IFACE Iface,
                 int Id)
{
    struct wpa_ssid *ssid;
    DWORD dwCount = 0;

    if (!Iface->bManualSelect)
    {
        for (ssid = Iface->wpa_s->conf->ssid; ssid; ssid = ssid->next)
            dwCount++;

        Iface->pSaved = HeapAlloc(GetProcessHeap(), 0, max(dwCount, 1) * sizeof(SUP_SAVED_NETWORK));
        if (!Iface->pSaved)
            return ERROR_NOT_ENOUGH_MEMORY;

        Iface->dwSaved = 0;
        for (ssid = Iface->wpa_s->conf->ssid; ssid; ssid = ssid->next)
        {
            Iface->pSaved[Iface->dwSaved].Id = ssid->id;
            Iface->pSaved[Iface->dwSaved].Disabled = ssid->disabled;
            Iface->dwSaved++;
        }
        Iface->bManualSelect = TRUE;
    }

    /* A new connection, not the end of the old one */
    eloop_cancel_timeout(SupRestoreTimeout, Iface, NULL);
    Iface->bRequestedDisconnect = FALSE;

    if (!SupCommand(Iface->wpa_s, NULL, 0, "SELECT_NETWORK %d", Id))
        return ERROR_GEN_FAILURE;

    return ERROR_SUCCESS;
}

/* Enables or disables a profile network, during a WlanConnect connection
 * only the saved state is changed */
static
VOID
SupSetAutoConnect(PSUP_IFACE Iface,
                  int Id,
                  BOOL bAutoConnect)
{
    PSUP_SAVED_NETWORK pSaved;
    DWORD i;

    if (Iface->bManualSelect)
    {
        for (i = 0; i < Iface->dwSaved; i++)
        {
            if (Iface->pSaved[i].Id == Id)
            {
                Iface->pSaved[i].Disabled = !bAutoConnect;
                return;
            }
        }

        pSaved = HeapReAlloc(GetProcessHeap(), 0, Iface->pSaved, (Iface->dwSaved + 1) * sizeof(SUP_SAVED_NETWORK));
        if (pSaved)
        {
            pSaved[Iface->dwSaved].Id = Id;
            pSaved[Iface->dwSaved].Disabled = !bAutoConnect;
            Iface->pSaved = pSaved;
            Iface->dwSaved++;
        }
        return;
    }

    if (bAutoConnect)
    {
        SupCommand(Iface->wpa_s, NULL, 0, "ENABLE_NETWORK %d", Id);
    }
    else if (!Iface->wpa_s->current_ssid || Iface->wpa_s->current_ssid->id != Id)
    {
        /* A manual profile is not used to connect, a connection of it stays */
        SupCommand(Iface->wpa_s, NULL, 0, "DISABLE_NETWORK %d", Id);
    }
}

static
void
SupStateHook(struct wpa_supplicant *wpa_s,
             enum wpa_states new_state,
             enum wpa_states old_state)
{
    PSUP_IFACE Iface;

    Iface = SupFindIfaceBySupplicant(wpa_s);
    if (!Iface)
        return;

    if (wpa_s->current_ssid)
        SupUpdateNetwork(Iface, wpa_s->current_ssid);

    if ((new_state == WPA_AUTHENTICATING || new_state == WPA_ASSOCIATING) &&
        !Iface->bAttempt && !Iface->bConnected)
    {
        Iface->bAttempt = TRUE;
        SupPostEvent(Iface, WlanSupEventConnectionStart, FALSE);
    }

    if (new_state == WPA_ASSOCIATING && old_state != WPA_ASSOCIATING)
        SupPostEvent(Iface, WlanSupEventAssociating, FALSE);

    if (new_state == WPA_ASSOCIATED && old_state < WPA_ASSOCIATED)
        SupPostEvent(Iface, WlanSupEventAssociated, FALSE);

    if (new_state == WPA_4WAY_HANDSHAKE && old_state < WPA_4WAY_HANDSHAKE)
        SupPostEvent(Iface, WlanSupEventAuthenticating, FALSE);

    /* Roaming and rekeying do not end the connection */
    if (new_state == WPA_COMPLETED && !Iface->bConnected)
    {
        Iface->bConnected = TRUE;
        Iface->bAttempt = FALSE;
        SupPostEvent(Iface, WlanSupEventLinkConnected, FALSE);
        SupPostEvent(Iface, WlanSupEventConnectionComplete, FALSE);
    }

    if (new_state < WPA_AUTHENTICATING && old_state >= WPA_AUTHENTICATING)
    {
        if (old_state >= WPA_ASSOCIATED)
            SupPostEvent(Iface, WlanSupEventLinkDisconnected, FALSE);

        if (Iface->bConnected)
        {
            Iface->bConnected = FALSE;
            SupPostEvent(Iface, WlanSupEventDisconnected, Iface->bRequestedDisconnect);

            /* Not in the state change, the commands change the state too */
            if (Iface->bManualSelect)
                eloop_register_timeout(0, 0, SupRestoreTimeout, Iface, NULL);
        }
        else if (Iface->bAttempt)
        {
            Iface->bAttempt = FALSE;
            SupPostEvent(Iface, WlanSupEventConnectionFail, old_state >= WPA_ASSOCIATED);
        }

        Iface->bRequestedDisconnect = FALSE;
    }
}

static
void
SupScanDoneHook(struct wpa_supplicant *wpa_s,
                int success)
{
    PSUP_IFACE Iface;

    Iface = SupFindIfaceBySupplicant(wpa_s);
    if (Iface)
        SupPostEvent(Iface, success ? WlanSupEventScanComplete : WlanSupEventScanFail, FALSE);
}

typedef struct _SUP_ENUM_REQUEST
{
    PWLANSUP_INTERFACE_INFO pInterfaces;
    DWORD dwCount;
} SUP_ENUM_REQUEST, *PSUP_ENUM_REQUEST;

static
DWORD
SupEnumRoutine(PVOID Context)
{
    PSUP_ENUM_REQUEST Request = Context;
    PSUP_IFACE Iface;
    DWORD dwCount = 0;

    for (Iface = SupIfaces; Iface; Iface = Iface->Next)
    {
        if (Iface->wpa_s)
            dwCount++;
    }

    Request->pInterfaces = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                     max(dwCount, 1) * sizeof(WLANSUP_INTERFACE_INFO));
    if (!Request->pInterfaces)
        return ERROR_NOT_ENOUGH_MEMORY;

    for (Iface = SupIfaces; Iface; Iface = Iface->Next)
    {
        if (!Iface->wpa_s)
            continue;

        Request->pInterfaces[Request->dwCount].Guid = Iface->Guid;
        lstrcpynW(Request->pInterfaces[Request->dwCount].Description,
                  Iface->Description,
                  ARRAYSIZE(Request->pInterfaces[Request->dwCount].Description));
        Request->pInterfaces[Request->dwCount].State = SupGetState(Iface->wpa_s);
        Request->dwCount++;
    }

    return ERROR_SUCCESS;
}

/* Appends the rates of a Supported Rates or Extended Supported Rates IE */
static
ULONG
SupAddRates(const u8 *pIe,
            PUCHAR pRates,
            ULONG Count,
            ULONG MaxCount)
{
    ULONG Index;

    if (!pIe)
        return Count;

    for (Index = 0; Index < pIe[1] && Count < MaxCount; Index++)
        pRates[Count++] = pIe[2 + Index];

    return Count;
}

typedef struct _SUP_BSSID_LIST_REQUEST
{
    const GUID *pGuid;
    PNDIS_802_11_BSSID_LIST_EX pList;
    DWORD dwSize;
} SUP_BSSID_LIST_REQUEST, *PSUP_BSSID_LIST_REQUEST;

#define SUP_BSSID_ENTRY_SIZE(bss) \
    ((FIELD_OFFSET(NDIS_WLAN_BSSID_EX, IEs) + sizeof(NDIS_802_11_FIXED_IEs) + (bss)->ie_len + 3) & ~3)

/* Gives the scan results of the supplicant as the miniport would */
static
DWORD
SupBssidListRoutine(PVOID Context)
{
    PSUP_BSSID_LIST_REQUEST Request = Context;
    struct wpa_supplicant *wpa_s;
    struct wpa_bss *bss;
    PNDIS_WLAN_BSSID_EX pEntry;
    PNDIS_802_11_FIXED_IEs pFixed;
    ULONG RateCount, Index;
    BOOL bOfdm;
    DWORD dwSize;

    wpa_s = SupFindSupplicant(Request->pGuid);
    if (!wpa_s)
        return ERROR_NOT_FOUND;

    dwSize = FIELD_OFFSET(NDIS_802_11_BSSID_LIST_EX, Bssid);
    dl_list_for_each(bss, &wpa_s->bss, struct wpa_bss, list)
    {
        dwSize += SUP_BSSID_ENTRY_SIZE(bss);
    }

    Request->pList = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max(dwSize, sizeof(NDIS_802_11_BSSID_LIST_EX)));
    if (!Request->pList)
        return ERROR_NOT_ENOUGH_MEMORY;

    pEntry = &Request->pList->Bssid[0];
    dl_list_for_each(bss, &wpa_s->bss, struct wpa_bss, list)
    {
        pEntry->Length = SUP_BSSID_ENTRY_SIZE(bss);
        os_memcpy(pEntry->MacAddress, bss->bssid, ETH_ALEN);
        pEntry->Ssid.SsidLength = (ULONG)min(bss->ssid_len, sizeof(pEntry->Ssid.Ssid));
        os_memcpy(pEntry->Ssid.Ssid, bss->ssid, pEntry->Ssid.SsidLength);
        pEntry->Privacy = (bss->caps & WLAN_CAPABILITY_PRIVACY) ? 1 : 0;
        pEntry->Rssi = bss->level;
        pEntry->Configuration.Length = sizeof(pEntry->Configuration);
        pEntry->Configuration.BeaconPeriod = bss->beacon_int;
        pEntry->Configuration.DSConfig = bss->freq * 1000;
        pEntry->InfrastructureMode = (bss->caps & WLAN_CAPABILITY_IBSS) ?
                                     Ndis802_11IBSS : Ndis802_11Infrastructure;

        RateCount = SupAddRates(wpa_bss_get_ie(bss, WLAN_EID_SUPP_RATES),
                                pEntry->SupportedRates, 0, sizeof(pEntry->SupportedRates));
        RateCount = SupAddRates(wpa_bss_get_ie(bss, WLAN_EID_EXT_SUPP_RATES),
                                pEntry->SupportedRates, RateCount, sizeof(pEntry->SupportedRates));

        /* Rates above 11 Mbit/s (in 500 kbit/s units) are OFDM */
        bOfdm = FALSE;
        for (Index = 0; Index < RateCount; Index++)
        {
            if ((pEntry->SupportedRates[Index] & 0x7F) > 22)
                bOfdm = TRUE;
        }

        if (bss->freq >= 4900)
            pEntry->NetworkTypeInUse = Ndis802_11OFDM5;
        else if (bOfdm)
            pEntry->NetworkTypeInUse = Ndis802_11OFDM24;
        else
            pEntry->NetworkTypeInUse = Ndis802_11DS;

        pEntry->IELength = (ULONG)(sizeof(NDIS_802_11_FIXED_IEs) + bss->ie_len);
        pFixed = (PNDIS_802_11_FIXED_IEs)pEntry->IEs;
        WPA_PUT_LE64(pFixed->Timestamp, bss->tsf);
        pFixed->BeaconInterval = bss->beacon_int;
        pFixed->Capabilities = bss->caps;
        os_memcpy(pEntry->IEs + sizeof(NDIS_802_11_FIXED_IEs), wpa_bss_ie_ptr(bss), bss->ie_len);

        Request->pList->NumberOfItems++;
        pEntry = (PNDIS_WLAN_BSSID_EX)((PUCHAR)pEntry + pEntry->Length);
    }

    Request->dwSize = dwSize;
    return ERROR_SUCCESS;
}

typedef struct _SUP_ASSOCIATION_REQUEST
{
    const GUID *pGuid;
    PNDIS_802_11_SSID pSsid;
} SUP_ASSOCIATION_REQUEST, *PSUP_ASSOCIATION_REQUEST;

static
DWORD
SupAssociationRoutine(PVOID Context)
{
    PSUP_ASSOCIATION_REQUEST Request = Context;
    struct wpa_supplicant *wpa_s;
    const u8 *pSsid = NULL;
    size_t SsidLength = 0;

    wpa_s = SupFindSupplicant(Request->pGuid);
    if (!wpa_s)
        return ERROR_NOT_FOUND;

    if (wpa_s->wpa_state != WPA_COMPLETED)
        return ERROR_NOT_CONNECTED;

    if (wpa_s->current_bss)
    {
        pSsid = wpa_s->current_bss->ssid;
        SsidLength = wpa_s->current_bss->ssid_len;
    }
    else if (wpa_s->current_ssid)
    {
        pSsid = wpa_s->current_ssid->ssid;
        SsidLength = wpa_s->current_ssid->ssid_len;
    }

    if (Request->pSsid)
    {
        os_memset(Request->pSsid, 0, sizeof(*Request->pSsid));
        Request->pSsid->SsidLength = (ULONG)min(SsidLength, sizeof(Request->pSsid->Ssid));
        if (pSsid)
            os_memcpy(Request->pSsid->Ssid, pSsid, Request->pSsid->SsidLength);
    }

    return ERROR_SUCCESS;
}

static
DWORD
SupScanRoutine(PVOID Context)
{
    struct wpa_supplicant *wpa_s;
    char szReply[32];

    wpa_s = SupFindSupplicant(Context);
    if (!wpa_s)
        return ERROR_NOT_FOUND;

    /* FAIL-BUSY: a scan is already running */
    if (!SupCommand(wpa_s, szReply, sizeof(szReply), "SCAN") &&
        os_strncmp(szReply, "FAIL-BUSY", 9) != 0)
    {
        return ERROR_GEN_FAILURE;
    }

    return ERROR_SUCCESS;
}

/* Finds a network of the configuration file by its id_str or its SSID */
static
struct wpa_ssid *
SupFindConfiguredNetwork(struct wpa_supplicant *wpa_s,
                         const char *pszName)
{
    struct wpa_ssid *ssid;
    size_t Length = os_strlen(pszName);

    for (ssid = wpa_s->conf->ssid; ssid; ssid = ssid->next)
    {
        if (ssid->id_str && os_strcmp(ssid->id_str, pszName) == 0)
            return ssid;
    }

    for (ssid = wpa_s->conf->ssid; ssid; ssid = ssid->next)
    {
        if (ssid->ssid_len == Length && os_memcmp(ssid->ssid, pszName, Length) == 0)
            return ssid;
    }

    return NULL;
}

static
BOOL
SupIsHex(const char *pszKey,
         size_t Length)
{
    size_t Index;

    if (os_strlen(pszKey) != Length)
        return FALSE;

    for (Index = 0; Index < Length; Index++)
    {
        if (!isxdigit((unsigned char)pszKey[Index]))
            return FALSE;
    }

    return TRUE;
}

/* The key goes into a control command, it ends at the line end */
static
BOOL
SupIsPrintable(const char *pszKey)
{
    for (; *pszKey; pszKey++)
    {
        if ((unsigned char)*pszKey < 0x20 || *pszKey == 0x7F)
            return FALSE;
    }

    return TRUE;
}

typedef struct _SUP_CONNECT_REQUEST
{
    const GUID *pGuid;
    const WLANSUP_CONNECT *pConnect;
} SUP_CONNECT_REQUEST, *PSUP_CONNECT_REQUEST;

static
DWORD
SupAddNetwork(PSUP_IFACE Iface,
              const WLANSUP_CONNECT *pConnect,
              int *pId)
{
    struct wpa_supplicant *wpa_s = Iface->wpa_s;
    char szSsid[2 * 32 + 1];
    char szReply[32];
    size_t KeyLength = os_strlen(pConnect->Key);
    int Id;

    if (pConnect->SsidLength == 0 || pConnect->SsidLength > 32 || !SupIsPrintable(pConnect->Key))
        return ERROR_INVALID_PARAMETER;

    switch (pConnect->Security)
    {
        case WlanSupSecurityOpen:
            break;
        case WlanSupSecurityWep:
#ifdef CONFIG_WEP
            if (KeyLength != 5 && KeyLength != 13 && !SupIsHex(pConnect->Key, 10) && !SupIsHex(pConnect->Key, 26))
                return ERROR_BAD_PROFILE;
            break;
#else
            /* The supplicant is built without WEP */
            return ERROR_NOT_SUPPORTED;
#endif
        case WlanSupSecurityWpaPsk:
        case WlanSupSecurityRsnPsk:
            if ((KeyLength < 8 || KeyLength > 63) && !SupIsHex(pConnect->Key, 64))
                return ERROR_BAD_PROFILE;
            break;
        default:
            return ERROR_INVALID_PARAMETER;
    }

    if (!SupCommand(wpa_s, szReply, sizeof(szReply), "ADD_NETWORK"))
        return ERROR_NOT_ENOUGH_MEMORY;
    Id = atoi(szReply);

    /* The SSID as hex, it may contain any byte */
    wpa_snprintf_hex(szSsid, sizeof(szSsid), pConnect->Ssid, pConnect->SsidLength);
    if (!SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d ssid %s", Id, szSsid))
        goto Failure;

    if (pConnect->bAdhoc && !SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d mode 1", Id))
        goto Failure;

    switch (pConnect->Security)
    {
        case WlanSupSecurityOpen:
            if (!SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d key_mgmt NONE", Id))
                goto Failure;
            break;

        case WlanSupSecurityWep:
            if (!SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d key_mgmt NONE", Id) ||
                !SupCommand(wpa_s, NULL, 0,
                            (KeyLength == 5 || KeyLength == 13) ? "SET_NETWORK %d wep_key0 \"%s\"" : "SET_NETWORK %d wep_key0 %s",
                            Id, pConnect->Key) ||
                !SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d wep_tx_keyidx 0", Id))
            {
                goto Failure;
            }
            break;

        case WlanSupSecurityWpaPsk:
        case WlanSupSecurityRsnPsk:
            if (!SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d key_mgmt WPA-PSK", Id) ||
                !SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d proto %s", Id,
                            pConnect->Security == WlanSupSecurityRsnPsk ? "RSN" : "WPA") ||
                !SupCommand(wpa_s, NULL, 0,
                            KeyLength == 64 ? "SET_NETWORK %d psk %s" : "SET_NETWORK %d psk \"%s\"",
                            Id, pConnect->Key))
            {
                goto Failure;
            }

            if (pConnect->Cipher != WlanSupCipherAny &&
                !SupCommand(wpa_s, NULL, 0, "SET_NETWORK %d pairwise %s", Id,
                            pConnect->Cipher == WlanSupCipherCcmp ? "CCMP" : "TKIP"))
            {
                goto Failure;
            }
            break;

        default:
            break;
    }

    *pId = Id;
    return ERROR_SUCCESS;

Failure:
    SupCommand(wpa_s, NULL, 0, "REMOVE_NETWORK %d", Id);
    return ERROR_BAD_PROFILE;
}

static
DWORD
SupConnectRoutine(PVOID Context)
{
    PSUP_CONNECT_REQUEST Request = Context;
    const WLANSUP_CONNECT *pConnect = Request->pConnect;
    PSUP_IFACE Iface;
    struct wpa_ssid *ssid;
    DWORD dwResult;
    int Id;

    Iface = SupFindIface(Request->pGuid);
    if (!Iface || !Iface->wpa_s)
        return ERROR_NOT_FOUND;

    if (pConnect->Security == WlanSupSecurityConfigured)
    {
        if (!pConnect->pszNetworkName)
            return ERROR_INVALID_PARAMETER;

        ssid = SupFindConfiguredNetwork(Iface->wpa_s, pConnect->pszNetworkName);
        if (!ssid)
            return ERROR_NOT_FOUND;
        Id = ssid->id;
    }
    else
    {
        /* Only one network of our own, the last connection replaces it */
        if (Iface->TempNetworkId >= 0)
        {
            SupCommand(Iface->wpa_s, NULL, 0, "REMOVE_NETWORK %d", Iface->TempNetworkId);
            Iface->TempNetworkId = -1;
        }

        dwResult = SupAddNetwork(Iface, pConnect, &Id);
        if (dwResult != ERROR_SUCCESS)
            return dwResult;
        Iface->TempNetworkId = Id;
        lstrcpynW(Iface->TempProfileName, pConnect->ProfileName, ARRAYSIZE(Iface->TempProfileName));
    }

    return SupSelectNetwork(Iface, Id);
}

typedef struct _SUP_CONNECT_PROFILE_REQUEST
{
    const GUID *pGuid;
    PCWSTR pszProfileName;
} SUP_CONNECT_PROFILE_REQUEST, *PSUP_CONNECT_PROFILE_REQUEST;

static
DWORD
SupConnectProfileRoutine(PVOID Context)
{
    PSUP_CONNECT_PROFILE_REQUEST Request = Context;
    PSUP_IFACE Iface;
    DWORD i;

    Iface = SupFindIface(Request->pGuid);
    if (!Iface || !Iface->wpa_s)
        return ERROR_NOT_FOUND;

    for (i = 0; i < Iface->dwProfiles; i++)
    {
        if (lstrcmpiW(Iface->pProfiles[i].Profile.Connect.ProfileName, Request->pszProfileName) == 0)
            return SupSelectNetwork(Iface, Iface->pProfiles[i].Id);
    }

    return ERROR_NOT_FOUND;
}

static
DWORD
SupDisconnectRoutine(PVOID Context)
{
    PSUP_IFACE Iface;

    Iface = SupFindIface(Context);
    if (!Iface || !Iface->wpa_s)
        return ERROR_NOT_FOUND;

    Iface->bRequestedDisconnect = TRUE;
    if (!SupCommand(Iface->wpa_s, NULL, 0, "DISCONNECT"))
    {
        Iface->bRequestedDisconnect = FALSE;
        return ERROR_GEN_FAILURE;
    }

    return ERROR_SUCCESS;
}

static
BOOL
SupSameConnect(const WLANSUP_CONNECT *pConnect1,
               const WLANSUP_CONNECT *pConnect2)
{
    return pConnect1->Security == pConnect2->Security &&
           pConnect1->SsidLength == pConnect2->SsidLength &&
           os_memcmp(pConnect1->Ssid, pConnect2->Ssid, pConnect1->SsidLength) == 0 &&
           pConnect1->bAdhoc == pConnect2->bAdhoc &&
           pConnect1->Cipher == pConnect2->Cipher &&
           os_strcmp(pConnect1->Key, pConnect2->Key) == 0;
}

typedef struct _SUP_SET_PROFILES_REQUEST
{
    const GUID *pGuid;
    const WLANSUP_PROFILE *pProfiles;
    DWORD dwCount;
} SUP_SET_PROFILES_REQUEST, *PSUP_SET_PROFILES_REQUEST;

static
DWORD
SupSetProfilesRoutine(PVOID Context)
{
    PSUP_SET_PROFILES_REQUEST Request = Context;
    PSUP_PROFILE_NETWORK pNew;
    PSUP_IFACE Iface;
    struct wpa_ssid *ssid;
    char szName[WLANSUP_MAX_NAME_LENGTH * 3];
    DWORD i, j, dwKept;
    int Id, Priority;

    Iface = SupFindIface(Request->pGuid);
    if (!Iface || !Iface->wpa_s)
        return ERROR_NOT_FOUND;

    pNew = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, max(Request->dwCount, 1) * sizeof(SUP_PROFILE_NETWORK));
    if (!pNew)
        return ERROR_NOT_ENOUGH_MEMORY;

    for (i = 0; i < Request->dwCount; i++)
    {
        pNew[i].Id = -1;
        pNew[i].Profile = Request->pProfiles[i];
        pNew[i].Profile.Connect.pszNetworkName = NULL;
    }

    /* Networks of unchanged profiles stay, a connection with them too */
    for (j = 0; j < Iface->dwProfiles; j++)
    {
        for (i = 0; i < Request->dwCount; i++)
        {
            if (pNew[i].Id < 0 &&
                lstrcmpiW(pNew[i].Profile.Connect.ProfileName, Iface->pProfiles[j].Profile.Connect.ProfileName) == 0 &&
                SupSameConnect(&pNew[i].Profile.Connect, &Iface->pProfiles[j].Profile.Connect))
            {
                pNew[i].Id = Iface->pProfiles[j].Id;
                if (pNew[i].Profile.bAutoConnect != Iface->pProfiles[j].Profile.bAutoConnect)
                    SupSetAutoConnect(Iface, pNew[i].Id, pNew[i].Profile.bAutoConnect);
                break;
            }
        }

        if (i == Request->dwCount)
            SupCommand(Iface->wpa_s, NULL, 0, "REMOVE_NETWORK %d", Iface->pProfiles[j].Id);
    }

    for (i = 0; i < Request->dwCount; i++)
    {
        /* The first profile comes first */
        Priority = (int)(Request->dwCount - i);

        if (pNew[i].Id < 0)
        {
            if (SupAddNetwork(Iface, &pNew[i].Profile.Connect, &Id) != ERROR_SUCCESS)
            {
                DPRINT1("Profile %S has no network\n", pNew[i].Profile.Connect.ProfileName);
                continue;
            }
            pNew[i].Id = Id;

            /* For wpa_cli */
            if (WideCharToMultiByte(CP_UTF8, 0, pNew[i].Profile.Connect.ProfileName, -1, szName, sizeof(szName), NULL, NULL) &&
                SupIsPrintable(szName))
            {
                SupCommand(Iface->wpa_s, NULL, 0, "SET_NETWORK %d id_str \"%s\"", Id, szName);
            }

            SupCommand(Iface->wpa_s, NULL, 0, "SET_NETWORK %d priority %d", Id, Priority);

            /* ADD_NETWORK makes it disabled */
            if (pNew[i].Profile.bAutoConnect)
                SupSetAutoConnect(Iface, Id, TRUE);
        }
        else
        {
            ssid = wpa_config_get_network(Iface->wpa_s->conf, pNew[i].Id);
            if (ssid && ssid->priority != Priority)
                SupCommand(Iface->wpa_s, NULL, 0, "SET_NETWORK %d priority %d", pNew[i].Id, Priority);
        }
    }

    /* Without the profiles which have no network */
    for (i = 0, dwKept = 0; i < Request->dwCount; i++)
    {
        if (pNew[i].Id >= 0)
            pNew[dwKept++] = pNew[i];
    }

    if (Iface->pProfiles)
    {
        SecureZeroMemory(Iface->pProfiles, Iface->dwProfiles * sizeof(SUP_PROFILE_NETWORK));
        HeapFree(GetProcessHeap(), 0, Iface->pProfiles);
    }
    Iface->pProfiles = pNew;
    Iface->dwProfiles = dwKept;

    return ERROR_SUCCESS;
}

static
VOID
SupReadConfigFileName(VOID)
{
    WCHAR szValue[MAX_PATH];
    WCHAR szPath[MAX_PATH];
    DWORD dwSize = sizeof(szValue) - sizeof(WCHAR);
    DWORD dwType;
    HKEY hKey;

    ZeroMemory(szValue, sizeof(szValue));
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Services\\WlanSvc\\Parameters",
                      0,
                      KEY_QUERY_VALUE,
                      &hKey) == ERROR_SUCCESS)
    {
        if (RegQueryValueExW(hKey, L"ConfigFile", NULL, &dwType, (LPBYTE)szValue, &dwSize) != ERROR_SUCCESS ||
            (dwType != REG_SZ && dwType != REG_EXPAND_SZ))
        {
            szValue[0] = UNICODE_NULL;
        }
        RegCloseKey(hKey);
    }

    if (!szValue[0])
        lstrcpynW(szValue, SUP_DEFAULT_CONFIG_FILE, ARRAYSIZE(szValue));

    SupConfigFile[0] = '\0';
    if (!ExpandEnvironmentStringsW(szValue, szPath, ARRAYSIZE(szPath)) ||
        GetFileAttributesW(szPath) == INVALID_FILE_ATTRIBUTES ||
        !WideCharToMultiByte(CP_ACP, 0, szPath, -1, SupConfigFile, sizeof(SupConfigFile), NULL, NULL))
    {
        /* No configuration file, the networks come from WlanConnect only */
        SupConfigFile[0] = '\0';
    }
}

static
DWORD
WINAPI
SupThreadRoutine(LPVOID lpParameter)
{
    struct wpa_params params;
    PSUP_IFACE Iface;

    if (os_program_init())
    {
        SupStartResult = ERROR_NOT_READY;
        SetEvent(SupReadyEvent);
        return 0;
    }

    SupReadConfigFileName();

    SupThreadId = GetCurrentThreadId();
    wpas_reactos_state_hook = SupStateHook;
    wpas_reactos_scan_done_hook = SupScanDoneHook;

    os_memset(&params, 0, sizeof(params));
    params.wpa_debug_level = MSG_INFO;

    SupGlobal = wpa_supplicant_init(&params);
    if (!SupGlobal)
    {
        DPRINT1("wpa_supplicant_init failed\n");
        os_program_deinit();
        SupStartResult = ERROR_NOT_READY;
        SetEvent(SupReadyEvent);
        return 0;
    }

    if (eloop_register_event(SupRequestEvent, sizeof(SupRequestEvent), SupRequestHandler, NULL, NULL) ||
        eloop_register_timeout(0, 0, SupProbeTimeout, NULL, NULL))
    {
        wpa_supplicant_deinit(SupGlobal);
        SupGlobal = NULL;
        os_program_deinit();
        SupStartResult = ERROR_NOT_ENOUGH_MEMORY;
        SetEvent(SupReadyEvent);
        return 0;
    }

    SupStartResult = ERROR_SUCCESS;
    SetEvent(SupReadyEvent);

    /* Not wpa_supplicant_run, its console handler would stop the
     * supplicant when a user logs off */
    eloop_run();

    eloop_cancel_timeout(SupProbeTimeout, NULL, NULL);
    eloop_cancel_timeout(SupRestoreTimeout, ELOOP_ALL_CTX, NULL);
    eloop_unregister_event(SupRequestEvent, sizeof(SupRequestEvent));

    /* No notifications while the interfaces go away */
    wpas_reactos_state_hook = NULL;
    wpas_reactos_scan_done_hook = NULL;

    /* Removes the interfaces too */
    wpa_supplicant_deinit(SupGlobal);
    SupGlobal = NULL;

    while (SupIfaces)
    {
        Iface = SupIfaces;
        SupIfaces = Iface->Next;
        if (Iface->pProfiles)
        {
            SecureZeroMemory(Iface->pProfiles, Iface->dwProfiles * sizeof(SUP_PROFILE_NETWORK));
            HeapFree(GetProcessHeap(), 0, Iface->pProfiles);
        }
        if (Iface->pSaved)
            HeapFree(GetProcessHeap(), 0, Iface->pSaved);
        HeapFree(GetProcessHeap(), 0, Iface);
    }

    os_program_deinit();
    return 0;
}

/* SERVICE THREADS ***********************************************************/

/* Runs the routine in the supplicant thread and waits until it is done */
static
DWORD
SupCall(PSUP_ROUTINE Routine,
        PVOID Context)
{
    HANDLE Handles[2];
    DWORD dwResult;

    /* The notification handlers call in the supplicant thread */
    if (SupThreadId && GetCurrentThreadId() == SupThreadId)
        return Routine(Context);

    if (!SupThread)
        return ERROR_SERVICE_NOT_ACTIVE;

    EnterCriticalSection(&SupRequestLock);

    SupRequestRoutine = Routine;
    SupRequestContext = Context;
    SetEvent(SupRequestEvent);

    Handles[0] = SupDoneEvent;
    Handles[1] = SupThread;
    if (WaitForMultipleObjects(2, Handles, FALSE, INFINITE) == WAIT_OBJECT_0)
        dwResult = SupRequestResult;
    else
        dwResult = ERROR_SERVICE_NOT_ACTIVE;

    LeaveCriticalSection(&SupRequestLock);
    return dwResult;
}

DWORD
WlanSupStart(VOID)
{
    HANDLE hThread;

    InitializeCriticalSection(&SupRequestLock);

    SupRequestEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    SupDoneEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    SupReadyEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!SupRequestEvent || !SupDoneEvent || !SupReadyEvent)
        return GetLastError();

    hThread = CreateThread(NULL, 0, SupThreadRoutine, NULL, 0, NULL);
    if (!hThread)
        return GetLastError();

    WaitForSingleObject(SupReadyEvent, INFINITE);
    if (SupStartResult != ERROR_SUCCESS)
    {
        WaitForSingleObject(hThread, INFINITE);
        CloseHandle(hThread);
        return SupStartResult;
    }

    SupThread = hThread;
    return ERROR_SUCCESS;
}

VOID
WlanSupStop(VOID)
{
    if (!SupThread)
        return;

    SupCall(SupTerminateRoutine, NULL);

    /* The handles stay, an RPC call may still wait on the thread */
    WaitForSingleObject(SupThread, 10 * 1000);
}

DWORD
WlanSupEnumInterfaces(PWLANSUP_INTERFACE_INFO *ppInterfaces,
                      PDWORD pdwCount)
{
    SUP_ENUM_REQUEST Request;
    DWORD dwResult;

    ZeroMemory(&Request, sizeof(Request));
    dwResult = SupCall(SupEnumRoutine, &Request);
    if (dwResult != ERROR_SUCCESS)
    {
        if (Request.pInterfaces)
            HeapFree(GetProcessHeap(), 0, Request.pInterfaces);
        return dwResult;
    }

    *ppInterfaces = Request.pInterfaces;
    *pdwCount = Request.dwCount;
    return ERROR_SUCCESS;
}

DWORD
WlanSupGetBssidList(const GUID *pInterfaceGuid,
                    PNDIS_802_11_BSSID_LIST_EX *ppList,
                    PDWORD pdwSize)
{
    SUP_BSSID_LIST_REQUEST Request;
    DWORD dwResult;

    ZeroMemory(&Request, sizeof(Request));
    Request.pGuid = pInterfaceGuid;
    dwResult = SupCall(SupBssidListRoutine, &Request);
    if (dwResult != ERROR_SUCCESS)
    {
        if (Request.pList)
            HeapFree(GetProcessHeap(), 0, Request.pList);
        return dwResult;
    }

    *ppList = Request.pList;
    *pdwSize = Request.dwSize;
    return ERROR_SUCCESS;
}

DWORD
WlanSupGetAssociation(const GUID *pInterfaceGuid,
                      PNDIS_802_11_SSID pSsid)
{
    SUP_ASSOCIATION_REQUEST Request;

    Request.pGuid = pInterfaceGuid;
    Request.pSsid = pSsid;
    return SupCall(SupAssociationRoutine, &Request);
}

DWORD
WlanSupScan(const GUID *pInterfaceGuid)
{
    return SupCall(SupScanRoutine, (PVOID)pInterfaceGuid);
}

DWORD
WlanSupConnect(const GUID *pInterfaceGuid,
               const WLANSUP_CONNECT *pConnect)
{
    SUP_CONNECT_REQUEST Request;

    Request.pGuid = pInterfaceGuid;
    Request.pConnect = pConnect;
    return SupCall(SupConnectRoutine, &Request);
}

DWORD
WlanSupConnectProfile(const GUID *pInterfaceGuid,
                      PCWSTR pszProfileName)
{
    SUP_CONNECT_PROFILE_REQUEST Request;

    Request.pGuid = pInterfaceGuid;
    Request.pszProfileName = pszProfileName;
    return SupCall(SupConnectProfileRoutine, &Request);
}

DWORD
WlanSupDisconnect(const GUID *pInterfaceGuid)
{
    return SupCall(SupDisconnectRoutine, (PVOID)pInterfaceGuid);
}

DWORD
WlanSupSetProfiles(const GUID *pInterfaceGuid,
                   const WLANSUP_PROFILE *pProfiles,
                   DWORD dwCount)
{
    SUP_SET_PROFILES_REQUEST Request;

    Request.pGuid = pInterfaceGuid;
    Request.pProfiles = pProfiles;
    Request.dwCount = dwCount;
    return SupCall(SupSetProfilesRoutine, &Request);
}
