/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The launcher for a screen reader (#2748). On Windows it answers UI Automation, the interface
   Narrator and NVDA read a window through, with the list nk_ui keeps of each frame
   (nk_ui_access_item): one element per control and per run of text, under the window, and an
   event when the focus moves. Written from Microsoft's UI Automation provider documentation.

   UI Automation calls the elements on threads of its own, while the list belongs to the thread
   that draws. So each frame's list is copied, and the elements read only the copy, under a
   lock; a press goes back to the drawing thread as a window message. Nothing is copied, and
   UIAutomationCore.dll is not loaded, until a program first asks for the window's elements. */

#include "player_ui_nk.h"

#ifndef _WIN32

/* No other system's screen reader is served yet: ACCESSIBILITY.md. */
PlayerUiAccess *player_ui_access_create(void *window, NkUi *ui) {
    (void)window;
    (void)ui;
    return NULL;
}

void player_ui_access_frame(PlayerUiAccess *access, float left_px, float top_px) {
    (void)access;
    (void)left_px;
    (void)top_px;
}

void player_ui_access_page(PlayerUiAccess *access) {
    (void)access;
}

void player_ui_access_destroy(PlayerUiAccess *access) {
    (void)access;
}

#else

#define COBJMACROS
#define INITGUID
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ole2.h>
#include <uiautomation.h>

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What tells one element from another between frames: a control's id is its own, while a text's
   may be a container's too, or drawn twice, so a text also counts how many came before it. */
typedef struct {
    NkUiId id;
    bool text;
    unsigned nth;
} AccessKey;

typedef struct {
    AccessKey key;
    NkUiAccessRole role;
    bool enabled;
    bool focusable;
    bool on;
    struct UiaRect rect;   /* client pixels; empty when none of it shows */
    WCHAR *words;
} AccessItem;

/* One frame's list. */
typedef struct {
    AccessItem *items;
    size_t count;
    NkUiId focused;
} AccessPage;

/* Shared by the player and every element handed out: a program may hold an element after the
   launcher closed. `window` and `ui` belong to the drawing thread, but `window` is read under
   the lock elsewhere; both are cleared as the launcher lets go. */
struct PlayerUiAccess {
    /* The window's own element, the tree's root. First, so that the pointer the player holds is
       also this interface's: test_player_screens.c reads the tree through it. */
    IRawElementProviderSimple simple;
    IRawElementProviderFragment fragment;
    IRawElementProviderFragmentRoot root;
    LONG refs;
    SRWLOCK lock;
    HWND window;
    bool window_focused;
    AccessPage page;
    /* The drawing thread's alone. */
    NkUi *ui;
    WNDPROC next;           /* the window procedure this one stands before */
    bool asked;             /* a program asked for the elements */
    NkUiId announced;       /* the control the last focus event named */
    float left_px;
    float top_px;
};

typedef struct {
    IRawElementProviderSimple simple;
    IRawElementProviderFragment fragment;
    IInvokeProvider invoke;
    IToggleProvider toggle;
    ISelectionItemProvider selection;
    LONG refs;
    PlayerUiAccess *access;
    AccessKey key;
} AccessElement;

#define ACCESS_OF(type, member, pointer) ((type *)(void *)((char *)(pointer) - offsetof(type, member)))
#define ACCESS_PROP L"NakagawaScreenReader"

/* ---- The system's functions ------------------------------------------------------ */

static struct {
    bool tried;
    bool ready;
    LRESULT (WINAPI *return_provider)(HWND, WPARAM, LPARAM, IRawElementProviderSimple *);
    HRESULT (WINAPI *host_provider)(HWND, IRawElementProviderSimple **);
    BOOL (WINAPI *listening)(void);
    HRESULT (WINAPI *raise_event)(IRawElementProviderSimple *, EVENTID);
    HRESULT (WINAPI *raise_property)(IRawElementProviderSimple *, PROPERTYID, VARIANT, VARIANT);
    HRESULT (WINAPI *raise_structure)(IRawElementProviderSimple *, enum StructureChangeType,
                                      int *, int);
    BSTR (WINAPI *alloc_string)(const OLECHAR *);
    void (WINAPI *free_string)(BSTR);
    SAFEARRAY *(WINAPI *create_array)(VARTYPE, LONG, ULONG);
    HRESULT (WINAPI *put_element)(SAFEARRAY *, LONG *, void *);
    HRESULT (WINAPI *destroy_array)(SAFEARRAY *);
} g_uia;

static bool access_symbol(HMODULE library, const char *name, void *out, size_t size) {
    FARPROC symbol = library != NULL ? GetProcAddress(library, name) : NULL;
    if (symbol == NULL || size != sizeof(symbol)) return false;
    memcpy(out, &symbol, size);
    return true;
}
#define ACCESS_SYMBOL(library, name, field) access_symbol(library, name, &g_uia.field, sizeof(g_uia.field))

static bool access_load(void) {
    HMODULE uia;
    HMODULE ole;
    if (g_uia.tried) return g_uia.ready;
    g_uia.tried = true;
    uia = LoadLibraryExW(L"UIAutomationCore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ole = LoadLibraryExW(L"oleaut32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_uia.ready =
        ACCESS_SYMBOL(uia, "UiaReturnRawElementProvider", return_provider) &&
        ACCESS_SYMBOL(uia, "UiaHostProviderFromHwnd", host_provider) &&
        ACCESS_SYMBOL(uia, "UiaClientsAreListening", listening) &&
        ACCESS_SYMBOL(uia, "UiaRaiseAutomationEvent", raise_event) &&
        ACCESS_SYMBOL(uia, "UiaRaiseAutomationPropertyChangedEvent", raise_property) &&
        ACCESS_SYMBOL(uia, "UiaRaiseStructureChangedEvent", raise_structure) &&
        ACCESS_SYMBOL(ole, "SysAllocString", alloc_string) &&
        ACCESS_SYMBOL(ole, "SysFreeString", free_string) &&
        ACCESS_SYMBOL(ole, "SafeArrayCreateVector", create_array) &&
        ACCESS_SYMBOL(ole, "SafeArrayPutElement", put_element) &&
        ACCESS_SYMBOL(ole, "SafeArrayDestroy", destroy_array);
    if (!g_uia.ready) {
        fprintf(stderr, "[PLAYER] Windows' UI Automation did not load (error %lu): a screen "
                        "reader cannot read the launcher\n", (unsigned long)GetLastError());
    }
    return g_uia.ready;
}

/* ---- The frame's list ------------------------------------------------------------- */

static bool access_same(AccessKey a, AccessKey b) {
    return a.id == b.id && a.text == b.text && a.nth == b.nth;
}

/* The item with this key, or `count` when the page no longer has it. */
static size_t access_find(const AccessPage *page, AccessKey key) {
    size_t i = 0u;
    while (i < page->count && !access_same(page->items[i].key, key)) ++i;
    return i;
}

static AccessKey access_control(NkUiId id) {
    AccessKey key = {id, false, 0u};
    return key;
}

static void access_page_free(AccessPage *page) {
    for (size_t i = 0u; i < page->count; ++i) free(page->items[i].words);
    free(page->items);
    memset(page, 0, sizeof(*page));
}

static WCHAR *access_words(const NkUi *ui, size_t index) {
    size_t length = nk_ui_access_words(ui, index, NULL, 0u);
    char *utf8 = length < INT_MAX ? (char *)malloc(length + 1u) : NULL;
    WCHAR *wide = utf8 != NULL ? (WCHAR *)calloc(length + 1u, sizeof(*wide)) : NULL;
    if (wide != NULL) {
        (void)nk_ui_access_words(ui, index, utf8, length + 1u);
        /* Never longer in UTF-16 units than in bytes; a broken byte reads as U+FFFD. */
        (void)MultiByteToWideChar(CP_UTF8, 0, utf8, (int)length, wide, (int)length);
    }
    free(utf8);
    return wide;
}

/* Copies the last frame's list. False, with nothing copied, when memory runs out. */
static bool access_page_read(const PlayerUiAccess *access, AccessPage *page) {
    const float density = nk_ui_density(access->ui);
    size_t count = nk_ui_access_count(access->ui);
    memset(page, 0, sizeof(*page));
    page->focused = nk_ui_focused(access->ui);
    if (count == 0u) return true;
    page->items = (AccessItem *)calloc(count, sizeof(*page->items));
    if (page->items == NULL) return false;
    for (size_t i = 0u; i < count; ++i) {
        AccessItem *item = &page->items[i];
        NkUiAccessItem drawn;
        if (!nk_ui_access_item(access->ui, i, &drawn)) break;
        item->words = access_words(access->ui, i);
        if (item->words == NULL) {
            access_page_free(page);
            return false;
        }
        item->key.id = drawn.id;
        item->key.text = drawn.role == NK_UI_ACCESS_TEXT;
        for (size_t k = 0u; item->key.text && k < i; ++k) {
            if (page->items[k].key.text && page->items[k].key.id == drawn.id) ++item->key.nth;
        }
        item->role = drawn.role;
        item->enabled = drawn.enabled;
        item->focusable = drawn.focusable;
        item->on = drawn.on;
        if (drawn.rect.w > 0.0f && drawn.rect.h > 0.0f) {
            item->rect.left = (double)(drawn.rect.x * density + access->left_px);
            item->rect.top = (double)(drawn.rect.y * density + access->top_px);
            item->rect.width = (double)(drawn.rect.w * density);
            item->rect.height = (double)(drawn.rect.h * density);
        }
        ++page->count;
    }
    return true;
}

/* A client rectangle on the screen. */
static struct UiaRect access_on_screen(HWND window, struct UiaRect rect) {
    POINT origin = {0, 0};
    if (rect.width > 0.0 && ClientToScreen(window, &origin)) {
        rect.left += origin.x;
        rect.top += origin.y;
    }
    return rect;
}

/* ---- Elements --------------------------------------------------------------------- */

static const IRawElementProviderSimpleVtbl g_element_simple;
static const IRawElementProviderFragmentVtbl g_element_fragment;
static const IInvokeProviderVtbl g_element_invoke;
static const IToggleProviderVtbl g_element_toggle;
static const ISelectionItemProviderVtbl g_element_selection;

static ULONG access_release(PlayerUiAccess *access) {
    LONG refs = InterlockedDecrement(&access->refs);
    if (refs == 0) {
        access_page_free(&access->page);
        free(access);
    }
    return (ULONG)refs;
}

/* A new reference to the element for `key`, or NULL with no memory left. */
static AccessElement *access_element(PlayerUiAccess *access, AccessKey key) {
    AccessElement *element = (AccessElement *)calloc(1u, sizeof(*element));
    if (element == NULL) return NULL;
    element->simple.lpVtbl = (IRawElementProviderSimpleVtbl *)&g_element_simple;
    element->fragment.lpVtbl = (IRawElementProviderFragmentVtbl *)&g_element_fragment;
    element->invoke.lpVtbl = (IInvokeProviderVtbl *)&g_element_invoke;
    element->toggle.lpVtbl = (IToggleProviderVtbl *)&g_element_toggle;
    element->selection.lpVtbl = (ISelectionItemProviderVtbl *)&g_element_selection;
    element->refs = 1;
    element->access = access;
    element->key = key;
    (void)InterlockedIncrement(&access->refs);
    return element;
}

/* The element for item `index` of the page (one past its end: none), as a fragment. Called
   with the lock held. */
static HRESULT access_fragment_at(PlayerUiAccess *access, size_t index,
                                  IRawElementProviderFragment **out) {
    AccessElement *element;
    *out = NULL;
    if (index >= access->page.count) return S_OK;
    element = access_element(access, access->page.items[index].key);
    if (element == NULL) return E_OUTOFMEMORY;
    *out = &element->fragment;
    return S_OK;
}

/* Copies the element's item as the last frame had it, its words left out. */
static bool element_item(AccessElement *element, AccessItem *out) {
    PlayerUiAccess *access = element->access;
    size_t index;
    bool found;
    AcquireSRWLockShared(&access->lock);
    index = access_find(&access->page, element->key);
    found = access->window != NULL && index < access->page.count;
    if (found) *out = access->page.items[index];
    ReleaseSRWLockShared(&access->lock);
    out->words = NULL;
    return found;
}

static HRESULT element_query(AccessElement *element, REFIID iid, void **out) {
    AccessItem item = {0};
    if (out == NULL) return E_POINTER;
    *out = NULL;
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IRawElementProviderSimple)) {
        *out = &element->simple;
    } else if (IsEqualIID(iid, &IID_IRawElementProviderFragment)) {
        *out = &element->fragment;
    } else if (element_item(element, &item)) {
        if (item.role == NK_UI_ACCESS_BUTTON && IsEqualIID(iid, &IID_IInvokeProvider)) {
            *out = &element->invoke;
        } else if (item.role == NK_UI_ACCESS_SWITCH && IsEqualIID(iid, &IID_IToggleProvider)) {
            *out = &element->toggle;
        } else if (item.role == NK_UI_ACCESS_TAB &&
                   IsEqualIID(iid, &IID_ISelectionItemProvider)) {
            *out = &element->selection;
        }
    }
    if (*out == NULL) return E_NOINTERFACE;
    (void)InterlockedIncrement(&element->refs);
    return S_OK;
}

static ULONG element_release(AccessElement *element) {
    LONG refs = InterlockedDecrement(&element->refs);
    if (refs == 0) {
        (void)access_release(element->access);
        free(element);
    }
    return (ULONG)refs;
}

/* The IUnknown methods of one of an object's interfaces, over the object's own. */
#define ACCESS_UNKNOWN(prefix, interface_type, object_type, member, query, release)               \
    static HRESULT STDMETHODCALLTYPE prefix##_query(interface_type *self, REFIID iid,             \
                                                    void **out) {                                 \
        return query(ACCESS_OF(object_type, member, self), iid, out);                             \
    }                                                                                             \
    static ULONG STDMETHODCALLTYPE prefix##_add_ref(interface_type *self) {                       \
        return (ULONG)InterlockedIncrement(&ACCESS_OF(object_type, member, self)->refs);          \
    }                                                                                             \
    static ULONG STDMETHODCALLTYPE prefix##_release(interface_type *self) {                       \
        return release(ACCESS_OF(object_type, member, self));                                     \
    }
#define ELEMENT_UNKNOWN(prefix, interface_type, member)                                           \
    ACCESS_UNKNOWN(prefix, interface_type, AccessElement, member, element_query, element_release)

ELEMENT_UNKNOWN(element_simple, IRawElementProviderSimple, simple)
ELEMENT_UNKNOWN(element_fragment, IRawElementProviderFragment, fragment)
ELEMENT_UNKNOWN(element_invoke, IInvokeProvider, invoke)
ELEMENT_UNKNOWN(element_toggle, IToggleProvider, toggle)
ELEMENT_UNKNOWN(element_selection, ISelectionItemProvider, selection)

/* Asks the drawing thread to focus the element's control and, with `press`, activate it. */
static UINT access_message(void) {
    static UINT message;
    if (message == 0u) message = RegisterWindowMessageW(L"NakagawaScreenReaderPress");
    return message;
}

static HRESULT element_act(AccessElement *element, bool press) {
    AccessItem item;
    HWND window;
    if (!element_item(element, &item)) return (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    if (item.key.text) return (HRESULT)UIA_E_INVALIDOPERATION;
    if (!item.focusable || (press && !item.enabled)) return (HRESULT)UIA_E_ELEMENTNOTENABLED;
    AcquireSRWLockShared(&element->access->lock);
    window = element->access->window;
    ReleaseSRWLockShared(&element->access->lock);
    if (window == NULL || !PostMessageW(window, access_message(), item.key.id, press ? 1 : 0)) {
        return (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_options(IRawElementProviderSimple *self,
                                                 enum ProviderOptions *out) {
    (void)self;
    if (out == NULL) return E_POINTER;
    *out = ProviderOptions_ServerSideProvider;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_pattern(IRawElementProviderSimple *self, PATTERNID id,
                                                 IUnknown **out) {
    AccessElement *element = ACCESS_OF(AccessElement, simple, self);
    const IID *iid = id == UIA_InvokePatternId ? &IID_IInvokeProvider
                   : id == UIA_TogglePatternId ? &IID_IToggleProvider
                   : id == UIA_SelectionItemPatternId ? &IID_ISelectionItemProvider : NULL;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    /* An interface the control's role does not have is no pattern, not an error. */
    if (iid != NULL) (void)element_query(element, iid, (void **)out);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_property(IRawElementProviderSimple *self, PROPERTYID id,
                                                  VARIANT *out) {
    AccessElement *element = ACCESS_OF(AccessElement, simple, self);
    PlayerUiAccess *access = element->access;
    const AccessItem *item;
    HRESULT result = S_OK;
    size_t index;
    bool flag = false;
    bool is_flag = true;
    if (out == NULL) return E_POINTER;
    memset(out, 0, sizeof(*out));  /* VT_EMPTY: a property this element does not give */
    AcquireSRWLockShared(&access->lock);
    index = access_find(&access->page, element->key);
    if (access->window == NULL || index >= access->page.count) {
        ReleaseSRWLockShared(&access->lock);
        return (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    }
    item = &access->page.items[index];
    switch (id) {
    case UIA_NamePropertyId:
        is_flag = false;
        out->bstrVal = g_uia.alloc_string(item->words);
        if (out->bstrVal != NULL) out->vt = VT_BSTR;
        else result = E_OUTOFMEMORY;
        break;
    case UIA_ControlTypePropertyId:
        /* A switch is a button that toggles, as Windows' own are. */
        is_flag = false;
        out->vt = VT_I4;
        out->lVal = item->role == NK_UI_ACCESS_TEXT ? UIA_TextControlTypeId
                  : item->role == NK_UI_ACCESS_TAB ? UIA_TabItemControlTypeId
                                                   : UIA_ButtonControlTypeId;
        break;
    case UIA_IsControlElementPropertyId:
    case UIA_IsContentElementPropertyId:
        flag = true;
        break;
    case UIA_IsEnabledPropertyId:
        flag = item->enabled;
        break;
    case UIA_IsKeyboardFocusablePropertyId:
        flag = item->focusable;
        break;
    case UIA_HasKeyboardFocusPropertyId:
        flag = access->window_focused && !item->key.text && item->key.id == access->page.focused;
        break;
    case UIA_IsOffscreenPropertyId:
        flag = !(item->rect.width > 0.0);
        break;
    default:
        is_flag = false;
        break;
    }
    if (is_flag) {
        out->vt = VT_BOOL;
        out->boolVal = flag ? VARIANT_TRUE : VARIANT_FALSE;
    }
    ReleaseSRWLockShared(&access->lock);
    return result;
}

static HRESULT STDMETHODCALLTYPE element_host(IRawElementProviderSimple *self,
                                              IRawElementProviderSimple **out) {
    (void)self;
    if (out == NULL) return E_POINTER;
    *out = NULL;   /* no window of its own */
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_navigate(IRawElementProviderFragment *self,
                                                  enum NavigateDirection direction,
                                                  IRawElementProviderFragment **out) {
    AccessElement *element = ACCESS_OF(AccessElement, fragment, self);
    PlayerUiAccess *access = element->access;
    HRESULT result = S_OK;
    size_t index;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    AcquireSRWLockShared(&access->lock);
    index = access_find(&access->page, element->key);
    if (access->window == NULL || index >= access->page.count) {
        result = (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    } else if (direction == NavigateDirection_Parent) {
        (void)InterlockedIncrement(&access->refs);
        *out = &access->fragment;
    } else if (direction == NavigateDirection_NextSibling) {
        result = access_fragment_at(access, index + 1u, out);
    } else if (direction == NavigateDirection_PreviousSibling && index > 0u) {
        result = access_fragment_at(access, index - 1u, out);
    }
    ReleaseSRWLockShared(&access->lock);
    return result;
}

static HRESULT STDMETHODCALLTYPE element_runtime_id(IRawElementProviderFragment *self,
                                                    SAFEARRAY **out) {
    AccessElement *element = ACCESS_OF(AccessElement, fragment, self);
    int parts[4] = {UiaAppendRuntimeId, element->key.text ? 1 : 0, (int)element->key.id,
                    (int)element->key.nth};
    if (out == NULL) return E_POINTER;
    *out = g_uia.create_array(VT_I4, 0, 4u);
    if (*out == NULL) return E_OUTOFMEMORY;
    for (LONG i = 0; i < 4; ++i) {
        HRESULT result = g_uia.put_element(*out, &i, &parts[i]);
        if (FAILED(result)) {
            (void)g_uia.destroy_array(*out);
            *out = NULL;
            return result;
        }
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_rect(IRawElementProviderFragment *self, struct UiaRect *out) {
    AccessElement *element = ACCESS_OF(AccessElement, fragment, self);
    AccessItem item;
    if (out == NULL) return E_POINTER;
    memset(out, 0, sizeof(*out));
    if (!element_item(element, &item)) return (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    AcquireSRWLockShared(&element->access->lock);
    *out = access_on_screen(element->access->window, item.rect);
    ReleaseSRWLockShared(&element->access->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE fragment_no_roots(IRawElementProviderFragment *self,
                                                   SAFEARRAY **out) {
    (void)self;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_set_focus(IRawElementProviderFragment *self) {
    return element_act(ACCESS_OF(AccessElement, fragment, self), false);
}

static HRESULT STDMETHODCALLTYPE element_root(IRawElementProviderFragment *self,
                                              IRawElementProviderFragmentRoot **out) {
    AccessElement *element = ACCESS_OF(AccessElement, fragment, self);
    if (out == NULL) return E_POINTER;
    (void)InterlockedIncrement(&element->access->refs);
    *out = &element->access->root;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_press(IInvokeProvider *self) {
    return element_act(ACCESS_OF(AccessElement, invoke, self), true);
}

static HRESULT STDMETHODCALLTYPE element_flip(IToggleProvider *self) {
    return element_act(ACCESS_OF(AccessElement, toggle, self), true);
}

static HRESULT STDMETHODCALLTYPE element_toggle_state(IToggleProvider *self,
                                                      enum ToggleState *out) {
    AccessItem item;
    if (out == NULL) return E_POINTER;
    *out = ToggleState_Off;
    if (!element_item(ACCESS_OF(AccessElement, toggle, self), &item)) {
        return (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    }
    *out = item.on ? ToggleState_On : ToggleState_Off;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_select(ISelectionItemProvider *self) {
    return element_act(ACCESS_OF(AccessElement, selection, self), true);
}

/* One tab shows at a time: none can be added to it, or taken from it. */
static HRESULT STDMETHODCALLTYPE element_select_refused(ISelectionItemProvider *self) {
    (void)self;
    return (HRESULT)UIA_E_INVALIDOPERATION;
}

static HRESULT STDMETHODCALLTYPE element_selected(ISelectionItemProvider *self, BOOL *out) {
    AccessItem item;
    if (out == NULL) return E_POINTER;
    *out = FALSE;
    if (!element_item(ACCESS_OF(AccessElement, selection, self), &item)) {
        return (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
    }
    *out = item.on ? TRUE : FALSE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE element_selection_container(ISelectionItemProvider *self,
                                                             IRawElementProviderSimple **out) {
    (void)self;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    return S_OK;
}

static const IRawElementProviderSimpleVtbl g_element_simple = {
    element_simple_query, element_simple_add_ref, element_simple_release,
    element_options, element_pattern, element_property, element_host
};
static const IRawElementProviderFragmentVtbl g_element_fragment = {
    element_fragment_query, element_fragment_add_ref, element_fragment_release,
    element_navigate, element_runtime_id, element_rect, fragment_no_roots, element_set_focus,
    element_root
};
static const IInvokeProviderVtbl g_element_invoke = {
    element_invoke_query, element_invoke_add_ref, element_invoke_release, element_press
};
static const IToggleProviderVtbl g_element_toggle = {
    element_toggle_query, element_toggle_add_ref, element_toggle_release, element_flip,
    element_toggle_state
};
static const ISelectionItemProviderVtbl g_element_selection = {
    element_selection_query, element_selection_add_ref, element_selection_release,
    element_select, element_select_refused, element_select_refused, element_selected,
    element_selection_container
};

/* ---- The window's own element ------------------------------------------------------ */

static HRESULT window_query(PlayerUiAccess *access, REFIID iid, void **out) {
    if (out == NULL) return E_POINTER;
    *out = IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IRawElementProviderSimple)
               ? (void *)&access->simple
         : IsEqualIID(iid, &IID_IRawElementProviderFragment) ? (void *)&access->fragment
         : IsEqualIID(iid, &IID_IRawElementProviderFragmentRoot) ? (void *)&access->root : NULL;
    if (*out == NULL) return E_NOINTERFACE;
    (void)InterlockedIncrement(&access->refs);
    return S_OK;
}

#define WINDOW_UNKNOWN(prefix, interface_type, member)                                            \
    ACCESS_UNKNOWN(prefix, interface_type, PlayerUiAccess, member, window_query, access_release)

WINDOW_UNKNOWN(window_simple, IRawElementProviderSimple, simple)
WINDOW_UNKNOWN(window_fragment, IRawElementProviderFragment, fragment)
WINDOW_UNKNOWN(window_root, IRawElementProviderFragmentRoot, root)

static HRESULT STDMETHODCALLTYPE window_pattern(IRawElementProviderSimple *self, PATTERNID id,
                                                IUnknown **out) {
    (void)self;
    (void)id;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    return S_OK;
}

/* The title, the role and the rest are the window's, which the system knows. */
static HRESULT STDMETHODCALLTYPE window_property(IRawElementProviderSimple *self, PROPERTYID id,
                                                 VARIANT *out) {
    (void)self;
    (void)id;
    if (out == NULL) return E_POINTER;
    memset(out, 0, sizeof(*out));
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_host(IRawElementProviderSimple *self,
                                             IRawElementProviderSimple **out) {
    PlayerUiAccess *access = ACCESS_OF(PlayerUiAccess, simple, self);
    HWND window;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    AcquireSRWLockShared(&access->lock);
    window = access->window;
    ReleaseSRWLockShared(&access->lock);
    return window != NULL ? g_uia.host_provider(window, out) : (HRESULT)UIA_E_ELEMENTNOTAVAILABLE;
}

static HRESULT STDMETHODCALLTYPE window_navigate(IRawElementProviderFragment *self,
                                                 enum NavigateDirection direction,
                                                 IRawElementProviderFragment **out) {
    PlayerUiAccess *access = ACCESS_OF(PlayerUiAccess, fragment, self);
    HRESULT result = S_OK;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    AcquireSRWLockShared(&access->lock);
    if (direction == NavigateDirection_FirstChild) {
        result = access_fragment_at(access, 0u, out);
    } else if (direction == NavigateDirection_LastChild && access->page.count > 0u) {
        result = access_fragment_at(access, access->page.count - 1u, out);
    }
    ReleaseSRWLockShared(&access->lock);
    return result;
}

static HRESULT STDMETHODCALLTYPE window_runtime_id(IRawElementProviderFragment *self,
                                                   SAFEARRAY **out) {
    return fragment_no_roots(self, out);   /* the system's own, from the window */
}

static HRESULT STDMETHODCALLTYPE window_rect(IRawElementProviderFragment *self, struct UiaRect *out) {
    (void)self;
    if (out == NULL) return E_POINTER;
    memset(out, 0, sizeof(*out));          /* likewise */
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_set_focus(IRawElementProviderFragment *self) {
    (void)self;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_self(IRawElementProviderFragment *self,
                                             IRawElementProviderFragmentRoot **out) {
    PlayerUiAccess *access = ACCESS_OF(PlayerUiAccess, fragment, self);
    if (out == NULL) return E_POINTER;
    (void)InterlockedIncrement(&access->refs);
    *out = &access->root;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_from_point(IRawElementProviderFragmentRoot *self, double x,
                                                   double y, IRawElementProviderFragment **out) {
    PlayerUiAccess *access = ACCESS_OF(PlayerUiAccess, root, self);
    HRESULT result = S_OK;
    size_t hit;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    AcquireSRWLockShared(&access->lock);
    hit = access->page.count;
    /* A control before the text around it, whose box may hold the control too; and of two, the
       one drawn last, which is on top. */
    for (size_t i = 0u; access->window != NULL && i < access->page.count; ++i) {
        const AccessItem *item = &access->page.items[i];
        const struct UiaRect rect = access_on_screen(access->window, item->rect);
        if (x >= rect.left && x < rect.left + rect.width && y >= rect.top &&
            y < rect.top + rect.height &&
            (hit == access->page.count || !item->key.text || access->page.items[hit].key.text)) {
            hit = i;
        }
    }
    result = access_fragment_at(access, hit, out);
    ReleaseSRWLockShared(&access->lock);
    return result;
}

static HRESULT STDMETHODCALLTYPE window_focused(IRawElementProviderFragmentRoot *self,
                                                IRawElementProviderFragment **out) {
    PlayerUiAccess *access = ACCESS_OF(PlayerUiAccess, root, self);
    HRESULT result = S_OK;
    if (out == NULL) return E_POINTER;
    *out = NULL;
    AcquireSRWLockShared(&access->lock);
    if (access->page.focused != 0u) {
        result = access_fragment_at(
            access, access_find(&access->page, access_control(access->page.focused)), out);
    }
    ReleaseSRWLockShared(&access->lock);
    return result;
}

static const IRawElementProviderSimpleVtbl g_window_simple = {
    window_simple_query, window_simple_add_ref, window_simple_release,
    element_options, window_pattern, window_property, window_host
};
static const IRawElementProviderFragmentVtbl g_window_fragment = {
    window_fragment_query, window_fragment_add_ref, window_fragment_release,
    window_navigate, window_runtime_id, window_rect, fragment_no_roots, window_set_focus,
    window_self
};
static const IRawElementProviderFragmentRootVtbl g_window_root = {
    window_root_query, window_root_add_ref, window_root_release, window_from_point, window_focused
};

/* ---- The drawing thread ------------------------------------------------------------- */

static VARIANT access_string(const WCHAR *words) {
    VARIANT value;
    memset(&value, 0, sizeof(value));
    value.bstrVal = g_uia.alloc_string(words);
    if (value.bstrVal != NULL) value.vt = VT_BSTR;
    return value;
}

static VARIANT access_number(LONG number) {
    VARIANT value;
    memset(&value, 0, sizeof(value));
    value.vt = VT_I4;
    value.lVal = number;
    return value;
}

static VARIANT access_flag(bool on) {
    VARIANT value;
    memset(&value, 0, sizeof(value));
    value.vt = VT_BOOL;
    value.boolVal = on ? VARIANT_TRUE : VARIANT_FALSE;
    return value;
}

/* Tells the listening programs what changed from `old` to the page now shown: which elements
   there are, the focus, and the words or the state of the control that has it. */
static void access_announce(PlayerUiAccess *access, const AccessPage *old) {
    const AccessPage *page = &access->page;   /* this thread alone replaces it */
    AccessElement *element;
    size_t now;
    size_t was;
    bool same = old->count == page->count;
    if (!g_uia.listening()) {
        access->announced = 0u;
        return;
    }
    for (size_t i = 0u; same && i < page->count; ++i) {
        same = access_same(old->items[i].key, page->items[i].key);
    }
    if (!same) {
        (void)g_uia.raise_structure(&access->simple, StructureChangeType_ChildrenInvalidated,
                                    NULL, 0);
    }
    now = access_find(page, access_control(page->focused));
    if (!access->window_focused || page->focused == 0u || now >= page->count) {
        access->announced = 0u;
        return;
    }
    element = access_element(access, page->items[now].key);
    if (element == NULL) return;
    if (page->focused != access->announced) {
        access->announced = page->focused;
        (void)g_uia.raise_event(&element->simple, UIA_AutomationFocusChangedEventId);
    } else if ((was = access_find(old, page->items[now].key)) < old->count) {
        const AccessItem *before = &old->items[was];
        const AccessItem *after = &page->items[now];
        if (wcscmp(before->words, after->words) != 0) {
            const VARIANT from = access_string(before->words);
            const VARIANT to = access_string(after->words);
            (void)g_uia.raise_property(&element->simple, UIA_NamePropertyId, from, to);
            g_uia.free_string(from.bstrVal);
            g_uia.free_string(to.bstrVal);
        }
        /* A key that has just become useless, say: the next press does nothing. */
        if (before->enabled != after->enabled) {
            (void)g_uia.raise_property(&element->simple, UIA_IsEnabledPropertyId,
                                       access_flag(before->enabled), access_flag(after->enabled));
        }
        if (after->role == NK_UI_ACCESS_SWITCH && before->on != after->on) {
            (void)g_uia.raise_property(&element->simple, UIA_ToggleToggleStatePropertyId,
                                       access_number(before->on ? ToggleState_On : ToggleState_Off),
                                       access_number(after->on ? ToggleState_On : ToggleState_Off));
        }
    }
    (void)element_release(element);
}

/* Replaces the copied page with the last frame's. With no memory for it the old one stays. */
static void access_update(PlayerUiAccess *access, bool announce) {
    AccessPage page;
    AccessPage old;
    if (!access_page_read(access, &page)) return;
    AcquireSRWLockExclusive(&access->lock);
    old = access->page;
    access->page = page;
    ReleaseSRWLockExclusive(&access->lock);
    if (announce) access_announce(access, &old);
    access_page_free(&old);
}

static void access_set_window_focused(PlayerUiAccess *access, bool focused) {
    AcquireSRWLockExclusive(&access->lock);
    access->window_focused = focused;
    ReleaseSRWLockExclusive(&access->lock);
    access->announced = 0u;   /* the next frame names the focused control again */
}

/* Lets go of the window: elements still held elsewhere answer that they are gone. */
static void access_detach(PlayerUiAccess *access) {
    AcquireSRWLockExclusive(&access->lock);
    access->window = NULL;
    ReleaseSRWLockExclusive(&access->lock);
    access->ui = NULL;
}

static LRESULT CALLBACK access_window_proc(HWND window, UINT message, WPARAM wparam,
                                           LPARAM lparam) {
    PlayerUiAccess *access = (PlayerUiAccess *)GetPropW(window, ACCESS_PROP);
    WNDPROC next;
    if (access == NULL) return DefWindowProcW(window, message, wparam, lparam);
    next = access->next;
    if (message == WM_NCDESTROY) {
        (void)RemovePropW(window, ACCESS_PROP);
        access_detach(access);
        (void)access_release(access);
    } else if (access->ui == NULL) {
        /* Let go of, and only passing messages on until the window goes. */
    } else if (message == WM_GETOBJECT && (LONG)lparam == UiaRootObjectId) {
        if (access_load()) {
            if (!access->asked) {
                access->asked = true;
                access_update(access, false);
            }
            return g_uia.return_provider(window, wparam, lparam, &access->simple);
        }
    } else if (message == WM_SETFOCUS || message == WM_KILLFOCUS) {
        access_set_window_focused(access, message == WM_SETFOCUS);
    } else if (message == access_message()) {
        (void)nk_ui_access_focus(access->ui, (NkUiId)wparam, lparam != 0);
        return 0;
    }
    return CallWindowProcW(next, window, message, wparam, lparam);
}

PlayerUiAccess *player_ui_access_create(void *window, NkUi *ui) {
    PlayerUiAccess *access;
    LONG_PTR previous;
    if (window == NULL || ui == NULL) return NULL;
    access = (PlayerUiAccess *)calloc(1u, sizeof(*access));
    if (access == NULL) return NULL;
    access->simple.lpVtbl = (IRawElementProviderSimpleVtbl *)&g_window_simple;
    access->fragment.lpVtbl = (IRawElementProviderFragmentVtbl *)&g_window_fragment;
    access->root.lpVtbl = (IRawElementProviderFragmentRootVtbl *)&g_window_root;
    InitializeSRWLock(&access->lock);
    access->refs = 1;   /* the window's, given back in WM_NCDESTROY */
    access->window = (HWND)window;
    access->window_focused = GetFocus() == access->window;
    access->ui = ui;
    access->next = (WNDPROC)GetWindowLongPtrW(access->window, GWLP_WNDPROC);
    if (access->next == NULL || !SetPropW(access->window, ACCESS_PROP, access)) {
        free(access);
        return NULL;
    }
    previous = SetWindowLongPtrW(access->window, GWLP_WNDPROC, (LONG_PTR)access_window_proc);
    if (previous == 0) {
        (void)RemovePropW(access->window, ACCESS_PROP);
        free(access);
        return NULL;
    }
    return access;
}

void player_ui_access_frame(PlayerUiAccess *access, float left_px, float top_px) {
    if (access == NULL || access->ui == NULL) return;
    access->left_px = left_px;
    access->top_px = top_px;
    if (access->asked) access_update(access, true);
}

void player_ui_access_page(PlayerUiAccess *access) {
    if (access != NULL) access->announced = 0u;
}

void player_ui_access_destroy(PlayerUiAccess *access) {
    HWND window;
    if (access == NULL || access->window == NULL) return;
    window = access->window;
    access_detach(access);
    /* UI Automation drops what it kept of the window. */
    if (access->asked) (void)g_uia.return_provider(window, 0, 0, NULL);
}

#endif /* _WIN32 */
