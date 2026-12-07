/****************************************************************************
** Meta object code from reading C++ file 'chatwin_bridge.h'
**
** Created by: The Qt Meta Object Compiler version 68 (Qt 6.8.0)
**
** WARNING! All changes made in this file will be lost!
*****************************************************************************/

#include "chatwin_bridge.h"
#include <QtCore/qmetatype.h>

#include <QtCore/qtmochelpers.h>

#include <memory>


#include <QtCore/qxptype_traits.h>
#if !defined(Q_MOC_OUTPUT_REVISION)
#error "The header file 'chatwin_bridge.h' doesn't include <QObject>."
#elif Q_MOC_OUTPUT_REVISION != 68
#error "This file was generated using the moc from 6.8.0. It"
#error "cannot be used with the include files from this version of Qt."
#error "(The moc has changed too much.)"
#endif

#ifndef Q_CONSTINIT
#define Q_CONSTINIT
#endif

QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
QT_WARNING_DISABLE_GCC("-Wuseless-cast")
namespace {

#ifdef QT_MOC_HAS_STRINGDATA
struct qt_meta_stringdata_CLASSChatBridgeENDCLASS_t {};
constexpr auto qt_meta_stringdata_CLASSChatBridgeENDCLASS = QtMocHelpers::stringData(
    "ChatBridge",
    "ev",
    "",
    "json",
    "userSent",
    "userSend",
    "text",
    "userInterrupt",
    "stop",
    "interrupt",
    "sendNow",
    "dropQueued",
    "index",
    "permAnswer",
    "rid",
    "decision",
    "refreshSessions",
    "newSession",
    "openSession",
    "uuid",
    "deleteSession",
    "renameSessionTo",
    "title",
    "copyText",
    "probeFiles",
    "jsonPaths",
    "openPreview",
    "path",
    "panelToggle",
    "panelSideOpen",
    "setMode",
    "mode",
    "setConfig",
    "configId",
    "value",
    "uiPref",
    "key",
    "setUiPref",
    "newSessionAt",
    "cwd",
    "openSessionAt",
    "setDefaultCwd",
    "pickDir",
    "start",
    "replay"
);
#else  // !QT_MOC_HAS_STRINGDATA
#error "qtmochelpers.h not found or too old."
#endif // !QT_MOC_HAS_STRINGDATA
} // unnamed namespace

Q_CONSTINIT static const uint qt_meta_data_CLASSChatBridgeENDCLASS[] = {

 // content:
      12,       // revision
       0,       // classname
       0,    0, // classinfo
      28,   14, // methods
       0,    0, // properties
       0,    0, // enums/sets
       0,    0, // constructors
       0,       // flags
       2,       // signalCount

 // signals: name, argc, parameters, tag, flags, initial metatype offsets
       1,    1,  182,    2, 0x06,    1 /* Public */,
       4,    0,  185,    2, 0x06,    3 /* Public */,

 // methods: name, argc, parameters, tag, flags, initial metatype offsets
       5,    1,  186,    2, 0x02,    4 /* Public */,
       7,    1,  189,    2, 0x02,    6 /* Public */,
       8,    0,  192,    2, 0x02,    8 /* Public */,
       9,    0,  193,    2, 0x02,    9 /* Public */,
      10,    1,  194,    2, 0x02,   10 /* Public */,
      11,    1,  197,    2, 0x02,   12 /* Public */,
      13,    2,  200,    2, 0x02,   14 /* Public */,
      16,    0,  205,    2, 0x02,   17 /* Public */,
      17,    0,  206,    2, 0x02,   18 /* Public */,
      18,    1,  207,    2, 0x02,   19 /* Public */,
      20,    1,  210,    2, 0x02,   21 /* Public */,
      21,    2,  213,    2, 0x02,   23 /* Public */,
      23,    1,  218,    2, 0x02,   26 /* Public */,
      24,    1,  221,    2, 0x02,   28 /* Public */,
      26,    1,  224,    2, 0x02,   30 /* Public */,
      28,    0,  227,    2, 0x02,   32 /* Public */,
      29,    0,  228,    2, 0x02,   33 /* Public */,
      30,    1,  229,    2, 0x02,   34 /* Public */,
      32,    2,  232,    2, 0x02,   36 /* Public */,
      35,    1,  237,    2, 0x02,   39 /* Public */,
      37,    2,  240,    2, 0x02,   41 /* Public */,
      38,    1,  245,    2, 0x02,   44 /* Public */,
      40,    2,  248,    2, 0x02,   46 /* Public */,
      41,    1,  253,    2, 0x02,   49 /* Public */,
      42,    1,  256,    2, 0x02,   51 /* Public */,
      44,    0,  259,    2, 0x102,   53 /* Public | MethodIsConst  */,

 // signals: parameters
    QMetaType::Void, QMetaType::QString,    3,
    QMetaType::Void,

 // methods: parameters
    QMetaType::Void, QMetaType::QString,    6,
    QMetaType::Void, QMetaType::QString,    6,
    QMetaType::Void,
    QMetaType::Void,
    QMetaType::Void, QMetaType::QString,    6,
    QMetaType::Void, QMetaType::Int,   12,
    QMetaType::Void, QMetaType::QString, QMetaType::QString,   14,   15,
    QMetaType::Void,
    QMetaType::Void,
    QMetaType::Void, QMetaType::QString,   19,
    QMetaType::Void, QMetaType::QString,   19,
    QMetaType::Void, QMetaType::QString, QMetaType::QString,   19,   22,
    QMetaType::Void, QMetaType::QString,    6,
    QMetaType::QString, QMetaType::QString,   25,
    QMetaType::Void, QMetaType::QString,   27,
    QMetaType::Bool,
    QMetaType::Bool,
    QMetaType::Void, QMetaType::QString,   31,
    QMetaType::Void, QMetaType::QString, QMetaType::QString,   33,   34,
    QMetaType::QString, QMetaType::QString,   36,
    QMetaType::Void, QMetaType::QString, QMetaType::QString,   36,   34,
    QMetaType::Void, QMetaType::QString,   39,
    QMetaType::Void, QMetaType::QString, QMetaType::QString,   19,   39,
    QMetaType::Void, QMetaType::QString,   39,
    QMetaType::QString, QMetaType::QString,   43,
    QMetaType::QString,

       0        // eod
};

Q_CONSTINIT const QMetaObject ChatBridge::staticMetaObject = { {
    QMetaObject::SuperData::link<QObject::staticMetaObject>(),
    qt_meta_stringdata_CLASSChatBridgeENDCLASS.offsetsAndSizes,
    qt_meta_data_CLASSChatBridgeENDCLASS,
    qt_static_metacall,
    nullptr,
    qt_incomplete_metaTypeArray<qt_meta_stringdata_CLASSChatBridgeENDCLASS_t,
        // Q_OBJECT / Q_GADGET
        QtPrivate::TypeAndForceComplete<ChatBridge, std::true_type>,
        // method 'ev'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'userSent'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        // method 'userSend'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'userInterrupt'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'stop'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        // method 'interrupt'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        // method 'sendNow'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'dropQueued'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<int, std::false_type>,
        // method 'permAnswer'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'refreshSessions'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        // method 'newSession'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        // method 'openSession'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'deleteSession'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'renameSessionTo'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'copyText'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'probeFiles'
        QtPrivate::TypeAndForceComplete<QString, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'openPreview'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'panelToggle'
        QtPrivate::TypeAndForceComplete<bool, std::false_type>,
        // method 'panelSideOpen'
        QtPrivate::TypeAndForceComplete<bool, std::false_type>,
        // method 'setMode'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'setConfig'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'uiPref'
        QtPrivate::TypeAndForceComplete<QString, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'setUiPref'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'newSessionAt'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'openSessionAt'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'setDefaultCwd'
        QtPrivate::TypeAndForceComplete<void, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'pickDir'
        QtPrivate::TypeAndForceComplete<QString, std::false_type>,
        QtPrivate::TypeAndForceComplete<const QString &, std::false_type>,
        // method 'replay'
        QtPrivate::TypeAndForceComplete<QString, std::false_type>
    >,
    nullptr
} };

void ChatBridge::qt_static_metacall(QObject *_o, QMetaObject::Call _c, int _id, void **_a)
{
    if (_c == QMetaObject::InvokeMetaMethod) {
        auto *_t = static_cast<ChatBridge *>(_o);
        (void)_t;
        switch (_id) {
        case 0: _t->ev((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 1: _t->userSent(); break;
        case 2: _t->userSend((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 3: _t->userInterrupt((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 4: _t->stop(); break;
        case 5: _t->interrupt(); break;
        case 6: _t->sendNow((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 7: _t->dropQueued((*reinterpret_cast< std::add_pointer_t<int>>(_a[1]))); break;
        case 8: _t->permAnswer((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])),(*reinterpret_cast< std::add_pointer_t<QString>>(_a[2]))); break;
        case 9: _t->refreshSessions(); break;
        case 10: _t->newSession(); break;
        case 11: _t->openSession((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 12: _t->deleteSession((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 13: _t->renameSessionTo((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])),(*reinterpret_cast< std::add_pointer_t<QString>>(_a[2]))); break;
        case 14: _t->copyText((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 15: { QString _r = _t->probeFiles((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])));
            if (_a[0]) *reinterpret_cast< QString*>(_a[0]) = std::move(_r); }  break;
        case 16: _t->openPreview((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 17: { bool _r = _t->panelToggle();
            if (_a[0]) *reinterpret_cast< bool*>(_a[0]) = std::move(_r); }  break;
        case 18: { bool _r = _t->panelSideOpen();
            if (_a[0]) *reinterpret_cast< bool*>(_a[0]) = std::move(_r); }  break;
        case 19: _t->setMode((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 20: _t->setConfig((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])),(*reinterpret_cast< std::add_pointer_t<QString>>(_a[2]))); break;
        case 21: { QString _r = _t->uiPref((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])));
            if (_a[0]) *reinterpret_cast< QString*>(_a[0]) = std::move(_r); }  break;
        case 22: _t->setUiPref((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])),(*reinterpret_cast< std::add_pointer_t<QString>>(_a[2]))); break;
        case 23: _t->newSessionAt((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 24: _t->openSessionAt((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])),(*reinterpret_cast< std::add_pointer_t<QString>>(_a[2]))); break;
        case 25: _t->setDefaultCwd((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1]))); break;
        case 26: { QString _r = _t->pickDir((*reinterpret_cast< std::add_pointer_t<QString>>(_a[1])));
            if (_a[0]) *reinterpret_cast< QString*>(_a[0]) = std::move(_r); }  break;
        case 27: { QString _r = _t->replay();
            if (_a[0]) *reinterpret_cast< QString*>(_a[0]) = std::move(_r); }  break;
        default: ;
        }
    } else if (_c == QMetaObject::IndexOfMethod) {
        int *result = reinterpret_cast<int *>(_a[0]);
        {
            using _t = void (ChatBridge::*)(const QString & );
            if (_t _q_method = &ChatBridge::ev; *reinterpret_cast<_t *>(_a[1]) == _q_method) {
                *result = 0;
                return;
            }
        }
        {
            using _t = void (ChatBridge::*)();
            if (_t _q_method = &ChatBridge::userSent; *reinterpret_cast<_t *>(_a[1]) == _q_method) {
                *result = 1;
                return;
            }
        }
    }
}

const QMetaObject *ChatBridge::metaObject() const
{
    return QObject::d_ptr->metaObject ? QObject::d_ptr->dynamicMetaObject() : &staticMetaObject;
}

void *ChatBridge::qt_metacast(const char *_clname)
{
    if (!_clname) return nullptr;
    if (!strcmp(_clname, qt_meta_stringdata_CLASSChatBridgeENDCLASS.stringdata0))
        return static_cast<void*>(this);
    return QObject::qt_metacast(_clname);
}

int ChatBridge::qt_metacall(QMetaObject::Call _c, int _id, void **_a)
{
    _id = QObject::qt_metacall(_c, _id, _a);
    if (_id < 0)
        return _id;
    if (_c == QMetaObject::InvokeMetaMethod) {
        if (_id < 28)
            qt_static_metacall(this, _c, _id, _a);
        _id -= 28;
    } else if (_c == QMetaObject::RegisterMethodArgumentMetaType) {
        if (_id < 28)
            *reinterpret_cast<QMetaType *>(_a[0]) = QMetaType();
        _id -= 28;
    }
    return _id;
}

// SIGNAL 0
void ChatBridge::ev(const QString & _t1)
{
    void *_a[] = { nullptr, const_cast<void*>(reinterpret_cast<const void*>(std::addressof(_t1))) };
    QMetaObject::activate(this, &staticMetaObject, 0, _a);
}

// SIGNAL 1
void ChatBridge::userSent()
{
    QMetaObject::activate(this, &staticMetaObject, 1, nullptr);
}
QT_WARNING_POP
