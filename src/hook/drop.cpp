// 人が対象の窓へドラッグ&ドロップしたものを、AIの操作中は断る。
// 対象が登録した受け口（IDropTarget）を、操作中だけ断る受け口で包む。操作していない間は、そのまま渡す。
// AIのドラッグ&ドロップは対応しておらず、始めた時点で止めるので、操作中に届くものはすべて対象の外から来ている。
#include "hook/state.h"

#include <ole2.h>

namespace hook {
namespace {

using namespace swan;

decltype(&::RegisterDragDrop) o_RegisterDragDrop = nullptr;

// OLEが受け口を記録する、窓のプロパティ。公開された仕様ではないので、使えなければ止める。
constexpr wchar_t kTargetProp[] = L"OleDropTargetInterface";

class Gate : public IDropTarget {
public:
    explicit Gate(IDropTarget* target) : target_(target) { target_->AddRef(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id != IID_IUnknown && id != IID_IDropTarget) return target_->QueryInterface(id, out);
        *out = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG left = InterlockedDecrement(&refs_);
        if (!left) {
            target_->Release();
            delete this;
        }
        return static_cast<ULONG>(left);
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL p, DWORD* effect) override {
        inside_ = !Active();
        return inside_ ? target_->DragEnter(data, keys, p, effect) : Refuse(effect);
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL p, DWORD* effect) override {
        return Pass() ? target_->DragOver(keys, p, effect) : Refuse(effect);
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        const bool inside = inside_;
        inside_ = false;
        return inside ? target_->DragLeave() : S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL p, DWORD* effect) override {
        if (!Pass()) return Refuse(effect);
        inside_ = false;
        return target_->Drop(data, keys, p, effect);
    }

private:
    virtual ~Gate() = default;
    static HRESULT Refuse(DWORD* effect) {
        if (effect) *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    // 対象に「入った」と伝えたドラッグだけを続ける。途中でAIの操作が始まったら、出ていったことにする。
    bool Pass() {
        if (inside_ && Active()) DragLeave();
        return inside_;
    }

    IDropTarget* target_;
    volatile LONG refs_ = 1;
    bool inside_ = false;
};

HRESULT Register(HWND h, IDropTarget* target) {
    Gate* gate = new Gate(target);
    const HRESULT hr = o_RegisterDragDrop(h, gate);
    gate->Release();  // 登録できていれば、OLEが持ち続ける
    return hr;
}

// 本物を呼ぶ前に、包んだものかどうかをメモリの中だけで見分ける
bool IsGate(IDropTarget* target) {
    static const auto* const table = [] {
        struct Dummy final : IDropTarget {
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
            ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
            ULONG STDMETHODCALLTYPE Release() override { return 1; }
            HRESULT STDMETHODCALLTYPE DragEnter(IDataObject*, DWORD, POINTL, DWORD*) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD*) override { return S_OK; }
            HRESULT STDMETHODCALLTYPE DragLeave() override { return S_OK; }
            HRESULT STDMETHODCALLTYPE Drop(IDataObject*, DWORD, POINTL, DWORD*) override { return S_OK; }
        } dummy;
        Gate* gate = new Gate(&dummy);
        const void* t = *reinterpret_cast<void**>(static_cast<IDropTarget*>(gate));
        gate->Release();
        return t;
    }();
    return *reinterpret_cast<void**>(target) == table;
}

HRESULT WINAPI H_RegisterDragDrop(HWND h, LPDROPTARGET target) {
    return target ? Register(h, target) : o_RegisterDragDrop(h, target);
}

BOOL CALLBACK WrapOne(HWND h, LPARAM) {
    if (!OwnedBy(h, GetCurrentThreadId())) return TRUE;
    auto* target = static_cast<IDropTarget*>(GetPropW(h, kTargetProp));
    if (!target || IsGate(target)) return TRUE;
    target->AddRef();
    HRESULT hr = RevokeDragDrop(h);
    if (SUCCEEDED(hr) && FAILED(hr = Register(h, target))) o_RegisterDragDrop(h, target);  // 元に戻す
    target->Release();
    if (FAILED(hr)) Stop(g_shared, kUnsupported, kHookDropTarget);  // 断れないまま続けない
    return TRUE;
}

}  // namespace

// 途中から適用した対象の、すでに登録されている受け口を包む。窓のスレッドで呼ぶ。
void GateDropTargets() {
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND h, LPARAM) -> BOOL {
            WrapOne(h, 0);
            EnumChildWindows(h, WrapOne, 0);
            return TRUE;
        },
        0);
}

bool CreateDropHooks() {
    return Hook(L"ole32.dll", "RegisterDragDrop", reinterpret_cast<void*>(&H_RegisterDragDrop),
                reinterpret_cast<void**>(&o_RegisterDragDrop));
}

}  // namespace hook
