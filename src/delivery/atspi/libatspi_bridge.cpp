#include "atspi_bridge.h"

#include <QByteArray>
#include <QLibrary>
#include <QString>

#include <mutex>

namespace voice::delivery::atspi {

namespace {

struct GError;
struct AtspiAccessible;
struct AtspiStateSet;
struct AtspiEditableText;
struct AtspiText;

using GBoolean = int;
using GInt = int;
using Guint = unsigned int;
using GChar = char;

using AtspiInitFn = int (*)();
using AtspiGetDesktopFn = AtspiAccessible *(*)(int);
using AtspiGetChildCountFn = GInt (*)(AtspiAccessible *, GError **);
using AtspiGetChildAtIndexFn = AtspiAccessible *(*)(AtspiAccessible *, GInt, GError **);
using AtspiGetProcessIdFn = Guint (*)(AtspiAccessible *, GError **);
using AtspiGetStateSetFn = AtspiStateSet *(*)(AtspiAccessible *);
using AtspiStateContainsFn = GBoolean (*)(AtspiStateSet *, GInt);
using AtspiGetEditableTextFn = AtspiEditableText *(*)(AtspiAccessible *);
using AtspiGetTextFn = AtspiText *(*)(AtspiAccessible *);
using AtspiTextCaretFn = GInt (*)(AtspiText *, GError **);
using AtspiTextCountFn = GInt (*)(AtspiText *, GError **);
using AtspiEditableInsertFn = GBoolean (*)(AtspiEditableText *, GInt, const GChar *, GInt, GError **);
using AtspiGetRoleFn = GInt (*)(AtspiAccessible *, GError **);
using AtspiRoleNameFn = const GChar *(*)(GInt);
using GObjectRefFn = void *(*)(void *);
using GObjectUnrefFn = void (*)(void *);
using GErrorFreeFn = void (*)(GError *);

// AtspiStateType 的实际值：EDITABLE=7，FOCUSABLE=11，FOCUSED=12。
// 已在 GTK4 zenity 的 text 节点上用 libatspi 直接验证：可编辑节点状态为
// [7, 11, 12]；按钮通常只有 [11]，因此 12 才表示 focused。
constexpr GInt kStateEditable = 7;
constexpr GInt kStateFocused = 12;

struct Found {
    AtspiAccessible *node = nullptr;
    bool sensitive = false;

    bool valid() const { return node != nullptr || sensitive; }
};

class LibAtspiBridge : public AtspiBridge {
public:
    bool isAvailable() const override
    {
        std::call_once(m_once, [this]() {
            auto *self = const_cast<LibAtspiBridge *>(this);
            self->m_ready = self->load();
            if (self->m_ready) {
                const int initResult = self->m_init();
                // atspi_init: 0 success, 1 already initialized, >1 error.
                self->m_ready = initResult >= 0 && initResult <= 1;
            }
        });
        return m_ready;
    }

    Result insertText(const QString &text, const TargetLease &lease) override
    {
        Result unavailable;
        unavailable.text = text;
        if (!isAvailable()) {
            unavailable.outcome = Outcome::Unsupported;
            unavailable.detail = QStringLiteral("libatspi 不可用");
            return unavailable;
        }
        if (lease.sensitive) {
            unavailable.outcome = Outcome::SensitiveBlocked;
            unavailable.detail = QStringLiteral("敏感输入框");
            return unavailable;
        }
        if (lease.pid <= 0) {
            unavailable.outcome = Outcome::TargetUnavailable;
            unavailable.detail = QStringLiteral("缺少目标 pid");
            return unavailable;
        }

        AtspiAccessible *desktop = m_getDesktop(0);
        if (!desktop) {
            unavailable.outcome = Outcome::TargetUnavailable;
            unavailable.detail = QStringLiteral("AT-SPI desktop 不可用");
            return unavailable;
        }

        int budget = 4000;
        Found found = findFocused(desktop, static_cast<Guint>(lease.pid), 0, &budget);
        m_gObjectUnref(desktop);

        if (!found.valid()) {
            unavailable.outcome = Outcome::TargetUnavailable;
            unavailable.detail = QStringLiteral("未找到目标进程的 focused editable");
            return unavailable;
        }
        if (found.sensitive) {
            m_gObjectUnref(found.node);
            unavailable.outcome = Outcome::SensitiveBlocked;
            unavailable.detail = QStringLiteral("AT-SPI 目标为密码/敏感控件");
            return unavailable;
        }

        AtspiEditableText *editable = m_getEditableText(found.node);
        AtspiText *textIface = m_getText(found.node);
        if (!editable || !textIface) {
            if (editable) {
                m_gObjectUnref(editable);
            }
            if (textIface) {
                m_gObjectUnref(textIface);
            }
            m_gObjectUnref(found.node);
            unavailable.outcome = Outcome::TargetUnavailable;
            unavailable.detail = QStringLiteral("目标不实现 EditableText/Text");
            return unavailable;
        }

        GError *error = nullptr;
        GInt caret = m_textGetCaretOffset(textIface, &error);
        clearError(error);
        error = nullptr;
        if (caret < 0) {
            caret = m_textGetCharacterCount(textIface, &error);
            clearError(error);
            error = nullptr;
        }
        if (caret < 0) {
            m_gObjectUnref(textIface);
            m_gObjectUnref(editable);
            m_gObjectUnref(found.node);
            unavailable.outcome = Outcome::Unsupported;
            unavailable.detail = QStringLiteral("无法读取光标位置");
            return unavailable;
        }

        const QByteArray utf8 = text.toUtf8();
        const bool inserted = m_insertText(editable, caret, utf8.constData(),
                                           utf8.size(), &error) != 0;
        const QString errorText = takeError(error);

        m_gObjectUnref(textIface);
        m_gObjectUnref(editable);
        m_gObjectUnref(found.node);

        Result result;
        result.text = text;
        if (inserted) {
            result.outcome = Outcome::Inserted;
            result.detail = QStringLiteral("AT-SPI 光标处插入");
            return result;
        }

        result.outcome = Outcome::Unsupported;
        result.detail = errorText.isEmpty()
                            ? QStringLiteral("AT-SPI insert_text 失败")
                            : QStringLiteral("AT-SPI insert_text 失败: %1").arg(errorText);
        return result;
    }

private:
    bool load()
    {
        m_atspi.setFileName(QStringLiteral("libatspi.so.0"));
        m_gobject.setFileName(QStringLiteral("libgobject-2.0.so.0"));
        m_glib.setFileName(QStringLiteral("libglib-2.0.so.0"));
        if (!m_atspi.load() || !m_gobject.load() || !m_glib.load()) {
            return false;
        }

        m_init = resolve<AtspiInitFn>(m_atspi, "atspi_init");
        m_getDesktop = resolve<AtspiGetDesktopFn>(m_atspi, "atspi_get_desktop");
        m_getChildCount = resolve<AtspiGetChildCountFn>(m_atspi, "atspi_accessible_get_child_count");
        m_getChildAtIndex = resolve<AtspiGetChildAtIndexFn>(m_atspi, "atspi_accessible_get_child_at_index");
        m_getProcessId = resolve<AtspiGetProcessIdFn>(m_atspi, "atspi_accessible_get_process_id");
        m_getStateSet = resolve<AtspiGetStateSetFn>(m_atspi, "atspi_accessible_get_state_set");
        m_stateContains = resolve<AtspiStateContainsFn>(m_atspi, "atspi_state_set_contains");
        m_getEditableText = resolve<AtspiGetEditableTextFn>(m_atspi, "atspi_accessible_get_editable_text_iface");
        m_getText = resolve<AtspiGetTextFn>(m_atspi, "atspi_accessible_get_text_iface");
        m_textGetCaretOffset = resolve<AtspiTextCaretFn>(m_atspi, "atspi_text_get_caret_offset");
        m_textGetCharacterCount = resolve<AtspiTextCountFn>(m_atspi, "atspi_text_get_character_count");
        m_insertText = resolve<AtspiEditableInsertFn>(m_atspi, "atspi_editable_text_insert_text");
        m_getRole = resolve<AtspiGetRoleFn>(m_atspi, "atspi_accessible_get_role");
        m_roleName = resolve<AtspiRoleNameFn>(m_atspi, "atspi_role_get_name");

        m_gObjectRef = resolve<GObjectRefFn>(m_gobject, "g_object_ref");
        m_gObjectUnref = resolve<GObjectUnrefFn>(m_gobject, "g_object_unref");
        m_gErrorFree = resolve<GErrorFreeFn>(m_glib, "g_error_free");

        return m_init && m_getDesktop && m_getChildCount && m_getChildAtIndex
               && m_getProcessId && m_getStateSet && m_stateContains
               && m_getEditableText && m_getText && m_textGetCaretOffset
               && m_textGetCharacterCount && m_insertText && m_getRole
               && m_roleName && m_gObjectRef && m_gObjectUnref && m_gErrorFree;
    }

    template <typename Fn>
    static Fn resolve(QLibrary &library, const char *name)
    {
        return reinterpret_cast<Fn>(library.resolve(name));
    }

    void clearError(GError *error) const
    {
        if (error && m_gErrorFree) {
            m_gErrorFree(error);
        }
    }

    QString takeError(GError *error) const
    {
        if (!error) {
            return {};
        }
        // GError 的前两个字段是 domain 和 code；message 在第三/第四字段，
        // 这里不解析结构体，只返回通用失败，避免依赖 GLib 头布局。
        clearError(error);
        return QStringLiteral("GError");
    }

    Found findFocused(AtspiAccessible *node, Guint targetPid, int depth, int *budget) const
    {
        if (!node || depth > 24 || !budget || *budget <= 0) {
            return {};
        }
        --(*budget);

        GError *error = nullptr;
        const Guint pid = m_getProcessId(node, &error);
        clearError(error);
        error = nullptr;
        // 根 desktop 节点的 pid 是 at-spi2-registryd，不是目标进程；
        // 只能在 depth>0 的 application 节点上做 pid 剪枝，否则整棵树都遍历不到。
        if (depth > 0 && pid != 0 && targetPid != 0 && pid != targetPid) {
            return {};
        }

        const GInt role = m_getRole(node, &error);
        clearError(error);
        error = nullptr;
        const char *roleName = m_roleName(role);
        const QString roleText = roleName ? QString::fromUtf8(roleName) : QString();
        const bool password = roleText.contains(QStringLiteral("password"), Qt::CaseInsensitive);

        AtspiStateSet *states = m_getStateSet(node);
        const bool focused = states && m_stateContains(states, kStateFocused) != 0;
        const bool editable = states && m_stateContains(states, kStateEditable) != 0;
        if (states) {
            m_gObjectUnref(states);
        }

        if (focused && editable) {
            AtspiEditableText *editableIface = m_getEditableText(node);
            if (editableIface) {
                m_gObjectUnref(editableIface);
                Found found;
                found.node = static_cast<AtspiAccessible *>(m_gObjectRef(node));
                found.sensitive = password;
                return found;
            }
        }
        if (focused && password) {
            Found found;
            found.node = static_cast<AtspiAccessible *>(m_gObjectRef(node));
            found.sensitive = true;
            return found;
        }

        const GInt childCount = m_getChildCount(node, &error);
        clearError(error);
        error = nullptr;
        if (childCount <= 0) {
            return {};
        }

        for (GInt i = 0; i < childCount && *budget > 0; ++i) {
            GError *childError = nullptr;
            AtspiAccessible *child = m_getChildAtIndex(node, i, &childError);
            clearError(childError);
            if (!child) {
                continue;
            }
            Found found = findFocused(child, targetPid, depth + 1, budget);
            m_gObjectUnref(child);
            if (found.valid()) {
                return found;
            }
        }
        return {};
    }

    mutable std::once_flag m_once;
    mutable bool m_ready = false;

    QLibrary m_atspi;
    QLibrary m_gobject;
    QLibrary m_glib;

    AtspiInitFn m_init = nullptr;
    AtspiGetDesktopFn m_getDesktop = nullptr;
    AtspiGetChildCountFn m_getChildCount = nullptr;
    AtspiGetChildAtIndexFn m_getChildAtIndex = nullptr;
    AtspiGetProcessIdFn m_getProcessId = nullptr;
    AtspiGetStateSetFn m_getStateSet = nullptr;
    AtspiStateContainsFn m_stateContains = nullptr;
    AtspiGetEditableTextFn m_getEditableText = nullptr;
    AtspiGetTextFn m_getText = nullptr;
    AtspiTextCaretFn m_textGetCaretOffset = nullptr;
    AtspiTextCountFn m_textGetCharacterCount = nullptr;
    AtspiEditableInsertFn m_insertText = nullptr;
    AtspiGetRoleFn m_getRole = nullptr;
    AtspiRoleNameFn m_roleName = nullptr;

    GObjectRefFn m_gObjectRef = nullptr;
    GObjectUnrefFn m_gObjectUnref = nullptr;
    GErrorFreeFn m_gErrorFree = nullptr;
};

} // namespace

std::shared_ptr<AtspiBridge> makeLibAtspiBridge()
{
    return std::make_shared<LibAtspiBridge>();
}

} // namespace voice::delivery::atspi
