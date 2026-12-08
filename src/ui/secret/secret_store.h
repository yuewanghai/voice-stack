#pragma once

#include <QString>

// 基于 libsecret / Secret Service 的 API Key 存储。
// 不依赖 QtKeychain，避免再引入一个运行时依赖；Qt 应用与 CLI 共用同一实现。
class SecretStore {
public:
    static bool isAvailable();

    // 查不到时返回空字符串。error 仅在 Secret Service 本身不可用/出错时写入。
    static QString lookupApiKey(QString *error = nullptr);
    static bool storeApiKey(const QString &key, QString *error = nullptr);
    static bool clearApiKey(QString *error = nullptr);

    // 仅用于诊断，不读取密钥内容。
    static QString backendName();
};
