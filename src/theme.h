#pragma once

#include <QByteArray>
#include <QFileSystemWatcher>
#include <QLocalSocket>
#include <QObject>
#include <QProcess>
#include <QTimer>

class Theme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString accent READ accent NOTIFY changed)
    Q_PROPERTY(QString accentForeground READ accentForeground NOTIFY changed)
    Q_PROPERTY(int radius READ radius NOTIFY changed)
    // The nearest Material.roundedScale value. Hyprland's rounding is a pixel
    // count; Material only accepts 0, 4, 8, 12, 16, or 28.
    Q_PROPERTY(int materialRadius READ materialRadius NOTIFY changed)

public:
    explicit Theme(const QString &currentDirectory = {}, QObject *parent = nullptr, const QString &hyprctl = {});
    ~Theme() override;

    QString accent() const { return m_accent; }
    QString accentForeground() const;
    int radius() const { return m_radius; }
    int materialRadius() const { return materialRadiusFor(m_radius); }

    static QString readAccent(const QString &path);
    // Nearest scale Material will accept. Ties round up, so 6 (Omarchy's
    // rounded-corners toggle) becomes 8 rather than staying sharp.
    static int materialRadiusFor(int radius);

signals:
    void changed();

private:
    void reload();
    void refreshRounding();
    void watchHyprland();

    QString m_directory;
    QString m_accent = "#FFD60A";
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
    QString m_hyprctl;
    int m_radius = 0;
    QProcess m_roundingProcess;
    QTimer m_roundingPoll, m_roundingTimeout;
    QLocalSocket m_hyprSocket;
    QByteArray m_hyprBuffer;
};
