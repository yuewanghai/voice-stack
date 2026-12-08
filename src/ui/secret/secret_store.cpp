#include "secret_store.h"

#include <QDebug>

#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
// Qt 把 signals 定义成宏，GLib 的 GDBusSignalInfo 成员也叫 signals。
#ifdef signals
#undef signals
#endif
#include <libsecret/secret.h>
#endif

namespace {

const char *kApplication = "voice-stack";
const char *kLabel = "Voice Stack API Key";

QString accountName()
{
    const QByteArray user = qgetenv("USER");
    return user.isEmpty() ? QStringLiteral("default") : QString::fromUtf8(user);
}

void setError(QString *error, const QString &message)
{
    if (error) {
        *error = message;
    }
}

#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
const SecretSchema kSchema = {
    "com.voicestack.ApiKey",
    SECRET_SCHEMA_NONE,
    {
        {"application", SECRET_SCHEMA_ATTRIBUTE_STRING},
        {"account", SECRET_SCHEMA_ATTRIBUTE_STRING},
        {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING},
    },
};

QString takePassword(gchar *value)
{
    if (!value) {
        return {};
    }
    const QString result = QString::fromUtf8(value);
    secret_password_free(value);
    return result;
}
#endif

} // namespace

bool SecretStore::isAvailable()
{
#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
    if (qEnvironmentVariableIsSet("VOICE_STACK_DISABLE_KEYRING")) {
        return false;
    }
    static const bool available = [] {
        GError *error = nullptr;
        SecretService *service = secret_service_get_sync(SECRET_SERVICE_NONE, nullptr, &error);
        if (!service) {
            if (error) {
                qInfo() << "Secret Service 不可用:" << error->message;
                g_error_free(error);
            }
            return false;
        }
        g_object_unref(service);
        return true;
    }();
    return available;
#else
    return false;
#endif
}

QString SecretStore::lookupApiKey(QString *error)
{
#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
    if (!isAvailable()) {
        setError(error, QStringLiteral("系统密钥环不可用"));
        return {};
    }
    GError *gerror = nullptr;
    gchar *value = secret_password_lookup_sync(&kSchema, nullptr, &gerror,
                                               "application", kApplication,
                                               "account", accountName().toUtf8().constData(),
                                               nullptr);
    if (gerror) {
        setError(error, QString::fromUtf8(gerror->message));
        g_error_free(gerror);
        return {};
    }
    return takePassword(value);
#else
    setError(error, QStringLiteral("构建时未启用 libsecret"));
    return {};
#endif
}

bool SecretStore::storeApiKey(const QString &key, QString *error)
{
#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
    if (!isAvailable()) {
        setError(error, QStringLiteral("系统密钥环不可用"));
        return false;
    }
    GError *gerror = nullptr;
    const gboolean ok = secret_password_store_sync(&kSchema,
                                                   SECRET_COLLECTION_DEFAULT,
                                                   kLabel,
                                                   key.toUtf8().constData(),
                                                   nullptr,
                                                   &gerror,
                                                   "application", kApplication,
                                                   "account", accountName().toUtf8().constData(),
                                                   nullptr);
    if (!ok || gerror) {
        if (gerror) {
            setError(error, QString::fromUtf8(gerror->message));
            g_error_free(gerror);
        } else {
            setError(error, QStringLiteral("写入系统密钥环失败"));
        }
        return false;
    }
    return true;
#else
    Q_UNUSED(key)
    setError(error, QStringLiteral("构建时未启用 libsecret"));
    return false;
#endif
}

bool SecretStore::clearApiKey(QString *error)
{
#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
    if (!isAvailable()) {
        setError(error, QStringLiteral("系统密钥环不可用"));
        return false;
    }
    GError *gerror = nullptr;
    const gboolean ok = secret_password_clear_sync(&kSchema, nullptr, &gerror,
                                                   "application", kApplication,
                                                   "account", accountName().toUtf8().constData(),
                                                   nullptr);
    if (!ok || gerror) {
        if (gerror) {
            setError(error, QString::fromUtf8(gerror->message));
            g_error_free(gerror);
        }
        return false;
    }
    return true;
#else
    setError(error, QStringLiteral("构建时未启用 libsecret"));
    return false;
#endif
}

QString SecretStore::backendName()
{
#if defined(VOICE_UI_HAVE_LIBSECRET) && VOICE_UI_HAVE_LIBSECRET
    return isAvailable() ? QStringLiteral("Secret Service") : QStringLiteral("未启用");
#else
    return QStringLiteral("未启用");
#endif
}
