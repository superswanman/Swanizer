#include "swanize/send.h"

#include "common/log.h"
#include "common/protocol.h"
#include "swanize/session.h"

#include <algorithm>
#include <cstdlib>
#include <map>

namespace {

using namespace swan;

struct Op {
    enum Kind { kMove, kMoveRel, kDown, kUp, kWheel, kKeyDown, kKeyUp, kChar, kWait } kind;
    int a = 0;
    int b = 0;
};

const std::map<std::wstring, int> kKeys = {
    {L"enter", VK_RETURN}, {L"tab", VK_TAB}, {L"esc", VK_ESCAPE}, {L"space", VK_SPACE},
    {L"backspace", VK_BACK}, {L"delete", VK_DELETE}, {L"insert", VK_INSERT}, {L"left", VK_LEFT},
    {L"right", VK_RIGHT}, {L"up", VK_UP}, {L"down", VK_DOWN}, {L"home", VK_HOME}, {L"end", VK_END},
    {L"pageup", VK_PRIOR}, {L"pagedown", VK_NEXT}, {L"shift", VK_SHIFT}, {L"ctrl", VK_CONTROL},
    {L"alt", VK_MENU}};

int KeyCode(const std::wstring& name) {
    const auto it = kKeys.find(name);
    if (it != kKeys.end()) return it->second;
    if (name.size() == 1) {
        const wchar_t c = name[0];
        if (c >= L'a' && c <= L'z') return c - L'a' + 'A';
        if (c >= L'0' && c <= L'9') return c;
    }
    if (name.size() >= 2 && name[0] == L'f') {
        const int n = _wtoi(name.c_str() + 1);
        if (n >= 1 && n <= 12) return VK_F1 + n - 1;
    }
    return 0;
}

bool IsExtended(int vk) {
    switch (vk) {
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_HOME: case VK_END:
        case VK_PRIOR: case VK_NEXT: case VK_INSERT: case VK_DELETE: return true;
    }
    return false;
}

int ButtonCode(const std::wstring& name) {
    if (name == L"left") return VK_LBUTTON;
    if (name == L"right") return VK_RBUTTON;
    if (name == L"middle") return VK_MBUTTON;
    return 0;
}

bool Number(const std::wstring& s, int& out) {
    wchar_t* end = nullptr;
    const long v = wcstol(s.c_str(), &end, 10);
    if (s.empty() || *end || v < -32768 || v > 32767) return false;
    out = static_cast<int>(v);
    return true;
}

// すべてを解釈し終えてから送る。途中まで送って、押しっぱなしになるのを避ける。
bool Parse(const std::vector<std::wstring>& args, std::vector<Op>& ops, std::wstring& error) {
    size_t i = 0;
    const auto fail = [&](const std::wstring& at) {
        error = T(L"操作を解釈できません: ", L"Can't understand the action: ") + at;
        return false;
    };
    const auto next = [&](std::wstring& s) { return i < args.size() ? (s = args[i++], true) : false; };
    const auto number = [&](int& n) {
        std::wstring s;
        return next(s) && Number(s, n);
    };
    while (i < args.size()) {
        const std::wstring name = args[i++];
        std::wstring s;
        int x = 0, y = 0;
        if (name == L"move" || name == L"moverel") {
            if (!number(x) || !number(y)) return fail(name);
            ops.push_back({name == L"move" ? Op::kMove : Op::kMoveRel, x, y});
        } else if (name == L"click" || name == L"rclick" || name == L"dblclick") {
            if (!number(x) || !number(y)) return fail(name);
            const int vk = name == L"rclick" ? VK_RBUTTON : VK_LBUTTON;
            ops.push_back({Op::kMove, x, y});
            for (int n = name == L"dblclick" ? 2 : 1; n > 0; --n) {
                ops.push_back({Op::kDown, vk});
                ops.push_back({Op::kUp, vk});
            }
        } else if (name == L"down" || name == L"up") {
            const int vk = next(s) ? ButtonCode(s) : 0;
            if (!vk) return fail(name);
            ops.push_back({name == L"down" ? Op::kDown : Op::kUp, vk});
        } else if (name == L"wheel" || name == L"wait") {
            if (!number(x) || (name == L"wait" && x < 0)) return fail(name);
            ops.push_back({name == L"wheel" ? Op::kWheel : Op::kWait, x});
        } else if (name == L"keydown" || name == L"keyup") {
            const int vk = next(s) ? KeyCode(s) : 0;
            if (!vk) return fail(name);
            ops.push_back({name == L"keydown" ? Op::kKeyDown : Op::kKeyUp, vk});
        } else if (name == L"key") {  // 例: key ctrl+a
            if (!next(s)) return fail(name);
            std::vector<int> keys;
            for (size_t from = 0; from <= s.size();) {
                const size_t plus = std::min(s.find(L'+', from), s.size());
                keys.push_back(KeyCode(s.substr(from, plus - from)));
                if (!keys.back()) return fail(L"key " + s);
                from = plus + 1;
            }
            for (int k : keys) ops.push_back({Op::kKeyDown, k});
            for (auto it = keys.rbegin(); it != keys.rend(); ++it) ops.push_back({Op::kKeyUp, *it});
        } else if (name == L"text") {
            if (!next(s)) return fail(name);
            for (wchar_t c : s) ops.push_back({Op::kChar, c});
        } else {
            return fail(name);
        }
    }
    if (ops.empty()) return fail(T(L"(空)", L"(empty)"));
    return true;
}

class Sender {
public:
    Sender(Shared* s, HANDLE event) : s_(s), event_(event) {}

    bool Send(const Op& op, std::wstring& error) {
        if (op.kind == Op::kWait) {
            Sleep(static_cast<DWORD>(op.a));
            return true;
        }
        const ULONGLONG begin = GetTickCount64();
        while (s_->tail - s_->head >= kEventCapacity - 1) {
            if (!Alive(error)) return false;
            if (GetTickCount64() - begin > 3000) {
                error = T(L"対象が入力を受け取らず、入力がたまっています", L"The target isn't taking input, and input is piling up");
                return false;
            }
            Sleep(5);
        }
        if (!Alive(error)) return false;

        InputEvent e{};
        e.time = GetTickCount();
        const auto setKey = [&](int vk, bool down) {
            if (down && !s_->asyncKeys[vk]) s_->asyncPressed[vk] = 1;
            s_->asyncKeys[vk] = down ? 1 : 0;
        };
        const auto setBoth = [&](int vk, bool down) {
            setKey(vk, down);
            if (vk == VK_SHIFT) setKey(VK_LSHIFT, down);
            if (vk == VK_CONTROL) setKey(VK_LCONTROL, down);
            if (vk == VK_MENU) setKey(VK_LMENU, down);
        };
        switch (op.kind) {
            case Op::kMove:
            case Op::kMoveRel: {
                // 対象のSetCursorPosと重なっても、どちらの変更も失わないようにする
                LONG old;
                POINT from, to;
                do {
                    old = s_->cursor;
                    from = UnpackPoint(old);
                    to = op.kind == Op::kMove ? POINT{op.a, op.b} : POINT{from.x + op.a, from.y + op.b};
                    to = ClampCursor(s_, to);
                } while (InterlockedCompareExchange(&s_->cursor, PackPoint(to), old) != old);
                e.type = kEventMove;
                // RawInputの移動量は、画面の端で止まっても減らない
                e.dx = op.kind == Op::kMove ? to.x - from.x : op.a;
                e.dy = op.kind == Op::kMove ? to.y - from.y : op.b;
                break;
            }
            case Op::kDown:
            case Op::kUp:
                e.type = op.kind == Op::kDown ? kEventButtonDown : kEventButtonUp;
                e.data = static_cast<uint32_t>(op.a);
                setBoth(op.a, op.kind == Op::kDown);
                break;
            case Op::kWheel:
                e.type = kEventWheel;
                e.data = static_cast<uint32_t>(op.a * WHEEL_DELTA);
                break;
            case Op::kKeyDown:
            case Op::kKeyUp:
                e.type = op.kind == Op::kKeyDown ? kEventKeyDown : kEventKeyUp;
                e.data = static_cast<uint32_t>(op.a);
                e.flags = IsExtended(op.a) ? kKeyExtended : 0;
                setBoth(op.a, op.kind == Op::kKeyDown);
                break;
            default:
                e.type = kEventChar;
                e.data = static_cast<uint32_t>(op.a);
                break;
        }
        const POINT p = UnpackPoint(s_->cursor);
        e.x = p.x;
        e.y = p.y;
        const_cast<InputEvent&>(s_->events[static_cast<ULONG>(s_->tail) % kEventCapacity]) = e;
        const LONG end = InterlockedIncrement(&s_->tail);  // 内容を書き終えてから公開する
        ++published_;
        SetEvent(event_);
        // GetCursorPosとGetAsyncKeyStateは送った時点で変わる。対象がボタンやキーを処理する前に
        // 次を送ると、押した位置などがずれるので待つ。処理が長いときは、人の操作と同じく先へ進む。
        if (op.kind != Op::kMove && op.kind != Op::kMoveRel) {
            const ULONGLONG sent = GetTickCount64();
            while (s_->settled - end < 0 && GetTickCount64() - sent < 500) {
                if (!Alive(error)) return false;
                Sleep(1);
            }
        }
        Sleep(8);
        return true;
    }

    bool Drain(std::wstring& error) {
        const ULONGLONG begin = GetTickCount64();
        while (s_->head != s_->tail) {
            if (!Alive(error)) return false;
            if (GetTickCount64() - begin > 3000) {
                error = T(L"対象が入力を受け取っていません", L"The target isn't taking input");
                return false;
            }
            Sleep(5);
        }
        Sleep(30);  // 最後の入力で未対応の経路に入った場合に気づけるようにする
        return Alive(error);
    }

    // Alt+F4のように、押した時点で対象が閉じた場合。届かなかったのが「離す」操作だけなら成功とみなす。
    bool ClosedByInput(const std::vector<Op>& ops) const {
        if (s_->mode != kEnded) return false;
        size_t next = published_;
        const LONG left = s_->tail - s_->head;
        // opsのうちkWaitは送られないので、送った数から逆にたどる
        std::vector<const Op*> real;
        for (const Op& op : ops) {
            if (op.kind != Op::kWait) real.push_back(&op);
        }
        next -= std::min(next, static_cast<size_t>(std::max<LONG>(left, 0)));
        return next > 0 && std::all_of(real.begin() + static_cast<ptrdiff_t>(next), real.end(), [](const Op* op) {
            return op->kind == Op::kUp || op->kind == Op::kKeyUp;
        });
    }

private:
    bool Alive(std::wstring& error) const {
        if (s_->mode == kActive && Beating(s_)) {
            return true;
        }
        error = s_->mode == kEnded ? T(L"対象が終了しました", L"The target exited") : T(L"セッションが止まっています", L"The session has stopped");
        return false;
    }

    Shared* s_;
    HANDLE event_;
    size_t published_ = 0;
};

}  // namespace

int SendCommand(const std::vector<std::wstring>& args, const std::wstring& key, std::wstring& error) {
    std::vector<Op> ops;
    if (!Parse(args, ops, error)) return 2;
    const Session session = OpenSession(&key, error);
    Shared* shared = session.shared;
    if (!shared) return 1;
    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, InputEventName(session.pid).text);
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kSendMutexName);
    if (!event || !mutex) {
        error = Format(T(L"セッションに接続できません: %lu", L"Can't connect to the session: %lu"), GetLastError());
        return 1;
    }
    // 入力を書き込むのは、同時に1つだけにする
    const DWORD wait = WaitForSingleObject(mutex, 5000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        error = T(L"別のsendが動作中です", L"Another send is in progress");
        return 1;
    }
    const LONG dropped = shared->dropped;
    Sender sender(shared, event);
    bool ok = true;
    for (const Op& op : ops) {
        if (!(ok = sender.Send(op, error))) break;
    }
    ok = (ok && sender.Drain(error)) || sender.ClosedByInput(ops);
    if (const LONG lost = shared->dropped - dropped; ok && lost > 0) {
        error = Format(T(L"行き先の窓がなく、%ld件の入力が届きませんでした。shotで確かめ、窓をクリックしてからやり直してください", L"%ld inputs had no window to go to and were not delivered. Check with shot, click a window, and try again"), lost);
        ok = false;
    }
    ReleaseMutex(mutex);
    return ok ? 0 : 1;
}
