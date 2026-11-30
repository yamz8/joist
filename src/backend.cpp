#include "backend.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>

#include "filepicker.h"
#include "labels.h"
#include "notifier.h"
#include "pdfexport.h"

Backend::~Backend() {
    if (m_lintelProbe && m_lintelProbe->state() != QProcess::NotRunning) {
        m_lintelProbe->kill();
        m_lintelProbe->waitForFinished(200);
    }
}

Backend::Backend(FilePicker *picker, const QString &directory, QObject *parent)
    : QObject(parent), m_picker(picker),
      m_directory(directory.isEmpty() ? ProjectStore::defaultDirectory() : directory) {
    QDir().mkpath(m_directory);

    // A save replaces the file, so watch the folder too and re-arm each time.
    m_reload.setSingleShot(true);
    m_reload.setInterval(150);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_reload.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_reload.start(); });
    connect(&m_reload, &QTimer::timeout, this, &Backend::reloadFromDisk);

    // Due dates count in days, so a new day re-renders every countdown.
    m_clock.setInterval(60 * 1000);
    connect(&m_clock, &QTimer::timeout, this, [this, day = QDate::currentDate()]() mutable {
        if (!m_today.isValid() && QDate::currentDate() != day) {
            day = QDate::currentDate();
            refreshProjects();
            emit projectChanged();
            checkOverdue();
        }
    });
    m_clock.start();
    m_overdue.setInterval(30 * 60 * 1000);
    connect(&m_overdue, &QTimer::timeout, this, &Backend::checkOverdue);

    if (m_picker) {
        connect(m_picker, &FilePicker::failed, this, &Backend::reportError);
        connect(m_picker, &FilePicker::openSelected, this, [this](const QUrl &url) {
            if (!m_pendingLink.isEmpty())
                listSheets(m_pendingLink, url.toLocalFile());
            m_pendingLink.clear();
        });
        connect(m_picker, &FilePicker::saveSelected, this, &Backend::saveTo);
    }

    refreshProjects();
    watch();
    // Tests pass their own directory and a fake lintel; only the real app
    // asks ahead of time, so the first open usually already knows.
    if (directory.isEmpty())
        probeLintel();
}

void Backend::setToday(const QDate &today) {
    m_today = today;
    refreshProjects();
    emit projectChanged();
}

void Backend::setNotifier(Notifier *notifier) {
    m_notifier = notifier;
    if (m_notifier)
        m_overdue.start();
}

// Projects -------------------------------------------------------------------

void Backend::refreshProjects() {
    QVariantList list;
    for (const QString &path : ProjectStore::files(m_directory)) {
        Project project;
        if (!ProjectStore::load(path, project, nullptr))
            continue;
        int open = 0, overdue = 0;
        for (const Item &item : project.items) {
            open += item.isOpen();
            overdue += item.isOverdue(today());
        }
        list.append(QVariantMap{{"file", path}, {"name", project.name}, {"number", project.number},
                                {"open", open}, {"overdue", overdue},
                                {"parties", project.parties}});
    }
    std::stable_sort(list.begin(), list.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap()["name"].toString().localeAwareCompare(b.toMap()["name"].toString()) < 0;
    });
    if (list != m_projects) {
        m_projects = list;
        emit projectsChanged();
    }
}

void Backend::watch() {
    const QStringList paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);
    m_watcher.addPath(m_directory);
    if (!m_file.isEmpty() && QFileInfo::exists(m_file))
        m_watcher.addPath(m_file);
}

void Backend::reloadFromDisk() {
    refreshProjects();
    if (!m_file.isEmpty()) {
        QFile file(m_file);
        if (file.open(QIODevice::ReadOnly)) {
            const QByteArray contents = file.readAll();
            // Our own saves come back here too; only someone else's reload.
            if (contents != m_saved) {
                Project project;
                QString error;
                if (ProjectStore::load(m_file, project, &error)) {
                    m_project = project;
                    m_saved = contents;
                    loadUndo();
                    emit projectChanged();
                }
            }
        }
    }
    watch();
}

void Backend::openLast() {
    QFile last(m_directory + "/.last");
    QString path = last.open(QIODevice::ReadOnly) ? QString::fromUtf8(last.readAll()).trimmed() : QString();
    if (!QFileInfo::exists(path) && m_projects.size() == 1)
        path = m_projects.first().toMap()["file"].toString();
    if (QFileInfo::exists(path))
        openProject(path);
}

bool Backend::createProject(const QString &name, const QString &number, const QStringList &parties) {
    if (name.trimmed().isEmpty()) {
        reportError(tr("Give the project a name."));
        return false;
    }
    Project project;
    project.name = name.trimmed();
    project.number = number.trimmed();
    // Stored in English, so a project reads the same in every language and
    // `joist pass RFI-1 Architect` matches the team the skill describes. The
    // usual three, in the order an RFI travels; the team dialog edits them.
    QStringList team = parties.isEmpty() ? QStringList{"Contractor", "Architect", "Owner"} : parties;
    for (const QString &party : team) {
        const QString trimmed = party.trimmed();
        if (trimmed.isEmpty()) {
            reportError(tr("A party needs a name."));
            return false;
        }
        for (const QString &existing : project.parties)
            if (existing.compare(trimmed, Qt::CaseInsensitive) == 0) {
                reportError(tr("%1 is already on the team.").arg(trimmed));
                return false;
            }
        project.parties.append(trimmed);
    }
    project.resubmitDays = 7;
    const QString path = ProjectStore::pathFor(m_directory, project);
    QString error;
    if (!ProjectStore::save(path, project, &error)) {
        reportError(error);
        return false;
    }
    refreshProjects();
    return openProject(path);
}

bool Backend::openProject(const QString &file, bool remember) {
    Project project;
    QString error;
    if (!ProjectStore::load(file, project, &error)) {
        reportError(error);
        return false;
    }
    QFile source(file);
    m_saved = source.open(QIODevice::ReadOnly) ? source.readAll() : QByteArray();
    m_file = QFileInfo(file).absoluteFilePath();
    m_project = project;
    loadUndo();
    QFile last(m_directory + "/.last");
    if (remember && last.open(QIODevice::WriteOnly))
        last.write(m_file.toUtf8());
    watch();
    emit projectChanged();
    return true;
}

void Backend::renameProject(const QString &name, const QString &number) {
    if (name.trimmed().isEmpty())
        return;
    change([&](Project &project) {
        project.name = name.trimmed();
        project.number = number.trimmed();
        return true;
    });
}

// Changes --------------------------------------------------------------------

bool Backend::locked(const std::function<bool()> &body) {
    if (m_file.isEmpty())
        return false;
    // The command line and the window both rewrite the whole file. The lock
    // makes the second one wait, then re-read, so neither save erases the other.
    QLockFile lock(m_file + ".lock");
    lock.setStaleLockTime(30000);
    if (!lock.tryLock(5000)) {
        reportError(tr("Someone else is saving this project. Try again."));
        return false;
    }
    if (!adoptDisk())
        return false;
    return body();
}

bool Backend::adoptDisk() {
    QFile file(m_file);
    if (!file.open(QIODevice::ReadOnly))
        return true;
    const QByteArray contents = file.readAll();
    if (contents == m_saved)
        return true;
    Project project;
    QString error;
    if (!ProjectStore::load(m_file, project, &error)) {
        reportError(error);
        return false;
    }
    m_project = project;
    m_saved = contents;
    loadUndo();
    return true;
}

bool Backend::change(const std::function<bool(Project &)> &edit) {
    if (!hasProject())
        return false;
    bool changed = false;
    const bool ok = locked([&] {
        const QJsonObject before = m_project.toJson();
        Project edited = m_project;
        if (!edit(edited) || edited.toJson() == before)
            return true;
        m_project = edited;
        m_undo.append(before);
        while (m_undo.size() > 50)
            m_undo.removeFirst();
        m_redo.clear();
        if (!save()) {
            m_project = Project::fromJson(before);
            m_undo.removeLast();
            return false;
        }
        changed = true;
        return true;
    });
    if (changed)
        emit projectChanged();
    return ok && changed;
}

bool Backend::save() {
    QString error;
    if (!ProjectStore::save(m_file, m_project, &error)) {
        reportError(error);
        return false;
    }
    QFile file(m_file);
    m_saved = file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    saveUndo();
    refreshProjects();
    watch();
    return true;
}

QString undoPath(const QString &projectFile) { return projectFile + ".undo"; }

void Backend::saveUndo() {
    QJsonArray undo, redo;
    for (const QJsonObject &snapshot : m_undo)
        undo.append(snapshot);
    for (const QJsonObject &snapshot : m_redo)
        redo.append(snapshot);
    QSaveFile file(undoPath(m_file));
    if (!file.open(QIODevice::WriteOnly)
        || file.write(QJsonDocument(QJsonObject{{"undo", undo}, {"redo", redo}}).toJson()) < 0 || !file.commit())
        reportError(tr("Could not save the undo history for %1.").arg(m_file));
}

void Backend::loadUndo() {
    m_undo.clear();
    m_redo.clear();
    const QFileInfo project(m_file);
    const QFileInfo side(undoPath(m_file));
    if (!side.exists())
        return;
    // A hand edit touches the project and not the sidecar. Restoring that
    // stack would throw the hand edit away, so drop it instead.
    if (project.lastModified() > side.lastModified().addMSecs(1500))
        return;
    QFile file(side.filePath());
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue &value : object["undo"].toArray())
        if (value.isObject())
            m_undo.append(value.toObject());
    for (const QJsonValue &value : object["redo"].toArray())
        if (value.isObject())
            m_redo.append(value.toObject());
}

void Backend::undo() {
    if (!hasProject())
        return;
    bool changed = false;
    locked([&] {
        if (m_undo.isEmpty())
            return true;
        m_redo.append(m_project.toJson());
        m_project = Project::fromJson(m_undo.takeLast());
        if (!save())
            return false;
        changed = true;
        return true;
    });
    if (changed)
        emit projectChanged();
}

void Backend::redo() {
    if (!hasProject())
        return;
    bool changed = false;
    locked([&] {
        if (m_redo.isEmpty())
            return true;
        m_undo.append(m_project.toJson());
        m_project = Project::fromJson(m_redo.takeLast());
        if (!save())
            return false;
        changed = true;
        return true;
    });
    if (changed)
        emit projectChanged();
}

Item *Backend::find(Project &project, const QString &code) {
    const int index = project.indexOf(code);
    return index < 0 ? nullptr : &project.items[index];
}

// Parties --------------------------------------------------------------------

bool Backend::addParty(const QString &name) {
    const QString party = name.trimmed();
    if (party.isEmpty())
        return false;
    return change([&](Project &project) {
        if (project.parties.contains(party))
            return false;
        project.parties.append(party);
        return true;
    });
}

bool Backend::removeParty(const QString &name) {
    for (const Item &item : m_project.items)
        if (item.isOpen() && item.ballInCourt == name) {
            reportError(tr("%1 still holds %2. Pass it on before removing them.").arg(name, item.code()));
            return false;
        }
    return change([&](Project &project) { return project.parties.removeAll(name) > 0; });
}

bool Backend::renameParty(const QString &from, const QString &to) {
    const QString name = to.trimmed();
    if (name.isEmpty() || name == from)
        return false;
    if (m_project.parties.contains(name)) {
        reportError(tr("%1 is already on the team.").arg(name));
        return false;
    }
    // A new company name carries through every item and its history.
    return change([&](Project &project) {
        const int index = project.parties.indexOf(from);
        if (index < 0)
            return false;
        project.parties[index] = name;
        for (Item &item : project.items) {
            if (item.ballInCourt == from)
                item.ballInCourt = name;
            for (Event &event : item.history) {
                if (event.from == from)
                    event.from = name;
                if (event.to == from)
                    event.to = name;
            }
        }
        return true;
    });
}

void Backend::moveParty(const QString &name, int step) {
    change([&](Project &project) {
        const int from = project.parties.indexOf(name);
        const int to = from + step;
        if (from < 0 || to < 0 || to >= project.parties.size())
            return false;
        project.parties.move(from, to);
        return true;
    });
}

void Backend::setDefaultDays(int rfi, int submittal, int resubmit) {
    if (rfi < 0 || submittal < 0 || resubmit < 0 || rfi > 365 || submittal > 365 || resubmit > 365) {
        reportError(tr("Days must be between 0 and 365."));
        return;
    }
    change([&](Project &project) {
        project.rfiDays = rfi;
        project.submittalDays = submittal;
        project.resubmitDays = resubmit;
        return true;
    });
}

// Items ----------------------------------------------------------------------

QString Backend::addItem(const QString &type, const QString &title, const QString &from, const QString &to,
                         int days) {
    if (!hasProject() || !isItemType(type))
        return {};
    QString code;
    const bool added = change([&](Project &project) {
        Item item;
        item.type = type;
        item.number = project.takeNumber(type);
        item.title = title.trimmed();
        item.created = today();
        // The first party raises items and the second answers them, which is
        // the contractor and the architect unless the team says otherwise.
        const QString sender = from.isEmpty() ? project.parties.value(0) : from;
        const QString receiver = !to.isEmpty() ? to : project.parties.value(1, sender);
        item.ballInCourt = receiver;
        item.due = today().addDays(days >= 0 ? days : project.defaultDays(type));
        item.history.append({today(), sender, receiver, {}, "submitted", {}, item.due});
        project.items.append(item);
        code = item.code();
        return true;
    });
    if (!added)
        code.clear();
    if (!code.isEmpty())
        emit itemAdded(code);
    return code;
}

QVariantMap Backend::itemMap(const Item &item) const {
    QVariantList history;
    for (const Event &event : item.history)
        history.append(QVariantMap{{"date", event.date.toString(Qt::ISODate)},
                                   {"from", event.from},
                                   {"to", event.to},
                                   {"note", event.note},
                                   {"action", event.action},
                                   {"answer", event.answer},
                                   {"due", event.due.toString(Qt::ISODate)}});
    QVariantList sheets;
    for (const SheetLink &link : item.sheets) {
        const QString file = resolvePath(link.file);
        sheets.append(QVariantMap{{"file", file}, {"fileName", QFileInfo(file).fileName()},
                                  {"sheet", link.sheet}, {"exists", QFileInfo::exists(file)}});
    }
    const QDate held = item.history.isEmpty() ? item.created : item.history.last().date;
    return {{"code", item.code()},
            {"type", item.type},
            {"number", item.number},
            {"revision", item.revision},
            {"title", item.title},
            {"question", item.question},
            {"answer", item.answer},
            {"spec", item.spec},
            {"created", item.created.toString(Qt::ISODate)},
            {"due", item.due.toString(Qt::ISODate)},
            {"closed", item.closed.toString(Qt::ISODate)},
            {"heldSince", held.toString(Qt::ISODate)},
            {"ballInCourt", item.ballInCourt},
            {"originator", item.originator()},
            {"action", item.action},
            {"open", item.isOpen()},
            {"overdue", item.isOverdue(today())},
            {"daysLeft", item.due.isValid() ? QVariant(int(today().daysTo(item.due))) : QVariant()},
            {"history", history},
            {"sheets", sheets}};
}

QVariantList Backend::items() const {
    QList<const Item *> sorted;
    for (const Item &item : m_project.items)
        sorted.append(&item);
    std::stable_sort(sorted.begin(), sorted.end(), [](const Item *a, const Item *b) {
        return a->type != b->type ? a->type < b->type : a->number < b->number;
    });
    QVariantList list;
    for (const Item *item : sorted)
        list.append(itemMap(*item));
    return list;
}

QVariantList Backend::board() const {
    QStringList holders = m_project.parties;
    for (const Item &item : m_project.items)
        if (item.isOpen() && !holders.contains(item.ballInCourt))
            holders.append(item.ballInCourt);
    QVariantList columns;
    for (const QString &party : holders) {
        QList<const Item *> held;
        for (const Item &item : m_project.items)
            if (item.isOpen() && item.ballInCourt == party)
                held.append(&item);
        // Most urgent first; items with no due date last.
        std::stable_sort(held.begin(), held.end(), [](const Item *a, const Item *b) {
            if (a->due.isValid() != b->due.isValid())
                return a->due.isValid();
            return a->due < b->due;
        });
        QVariantList list;
        int overdue = 0;
        for (const Item *item : held) {
            list.append(itemMap(*item));
            overdue += item->isOverdue(today());
        }
        columns.append(QVariantMap{{"party", party}, {"items", list}, {"overdue", overdue}});
    }
    return columns;
}

QVariantMap Backend::item(const QString &code) const {
    const int index = m_project.indexOf(code);
    return index < 0 ? QVariantMap() : itemMap(m_project.items[index]);
}

void Backend::setField(const QString &code, const QString &field, const QString &value) {
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item)
            return false;
        if (field == "title") item->title = value;
        else if (field == "question") item->question = value;
        else if (field == "answer") item->answer = value;
        else if (field == "spec") item->spec = value.trimmed();
        else if (field == "due") {
            const QDate due = QDate::fromString(value, Qt::ISODate);
            if (!due.isValid())
                return false;
            item->due = due;
        } else
            return false;
        return true;
    });
}

void Backend::shiftDue(const QString &code, int days) {
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item || !item->isOpen())
            return false;
        const QDate due = (item->due.isValid() ? item->due : today()).addDays(days);
        if (due == item->due)
            return false;
        item->due = due;
        item->history.append({today(), item->ballInCourt, item->ballInCourt, {}, "due", {}, due});
        return true;
    });
}

QString Backend::suggestedRecipient(const QString &code) const {
    const int index = m_project.indexOf(code);
    if (index < 0)
        return m_project.parties.value(0);
    const Item &item = m_project.items[index];
    // Back to whoever passed it here, else the next party along.
    for (auto it = item.history.crbegin(); it != item.history.crend(); ++it)
        if (it->to == item.ballInCourt && !it->from.isEmpty() && it->from != item.ballInCourt)
            return it->from;
    const int at = m_project.parties.indexOf(item.ballInCourt);
    return m_project.parties.value((at + 1) % qMax(1, int(m_project.parties.size())));
}

void Backend::passTo(const QString &code, const QString &party, int days, const QString &note) {
    if (party.isEmpty())
        return;
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item || !item->isOpen())
            return false;
        if (party == item->ballInCourt) {
            reportError(tr("%1 already holds %2.").arg(party, item->code()));
            return false;
        }
        const QDate due = today().addDays(qMax(0, days));
        item->history.append({today(), item->ballInCourt, party, note.trimmed(), {}, {}, due});
        item->ballInCourt = party;
        item->due = due;
        return true;
    });
}

void Backend::closeItem(const QString &code, const QString &action, const QString &answer, const QString &note) {
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item || !item->isOpen() || !::closingActions(item->type).contains(action))
            return false;
        const QString text = answer.trimmed();
        // Withdrawn can be silent. A revision needs a comment or a note.
        // Anything else that closes the item needs the answer itself.
        if (action == "revise-resubmit") {
            if (text.isEmpty() && note.trimmed().isEmpty()) {
                reportError(tr("Write what has to change."));
                return false;
            }
        } else if (action != "withdrawn" && text.isEmpty()) {
            reportError(item->type == "rfi" ? tr("Write the answer first.") : tr("Write the review comments first."));
            return false;
        }
        if (!text.isEmpty())
            item->answer = text;
        const QString back = item->originator().isEmpty() ? project.parties.value(0) : item->originator();
        QDate due;
        if (action == "revise-resubmit")
            due = today().addDays(project.resubmitDays);
        item->history.append({today(), item->ballInCourt, back, note.trimmed(), action, text, due});
        // A submittal sent back for revision stays open as the next revision,
        // in the hands of whoever submitted it.
        if (action == "revise-resubmit") {
            ++item->revision;
            item->ballInCourt = back;
            item->due = due;
            return true;
        }
        item->action = action;
        item->closed = today();
        item->ballInCourt.clear();
        return true;
    });
}

void Backend::reopen(const QString &code) {
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item || item->isOpen())
            return false;
        // Back with whoever closed it.
        const QString holder = item->history.isEmpty() ? project.parties.value(1) : item->history.last().from;
        item->ballInCourt = holder;
        item->closed = QDate();
        item->action.clear();
        item->due = today().addDays(project.defaultDays(item->type));
        item->history.append({today(), {}, holder, {}, "reopened", {}, item->due});
        return true;
    });
}

void Backend::deleteItem(const QString &code) {
    change([&](Project &project) {
        const int index = project.indexOf(code);
        if (index < 0)
            return false;
        project.items.removeAt(index);
        return true;
    });
}

QStringList Backend::closingActions(const QString &type) const { return ::closingActions(type); }

QString Backend::actionLabel(const QString &action) const { return Labels::action(action); }

QString Backend::typeLabel(const QString &type) const { return Labels::type(type); }

QString Backend::statusLabel(const QVariantMap &item) const {
    return Labels::status(item["open"].toBool(), item["overdue"].toBool(), item["action"].toString());
}

// Lintel ---------------------------------------------------------------------

void Backend::linkSheet(const QString &code) {
    if (m_project.indexOf(code) < 0 || !m_picker)
        return;
    m_pendingLink = code;
    m_picker->openPdf(tr("Pick a drawing set"));
}

void Backend::listSheets(const QString &code, const QString &file) {
    if (file.isEmpty())
        return;
    auto *process = new QProcess(this);
    m_listingSheets = true;
    emit listingSheetsChanged();
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        reportError(tr("Joist reads drawing sets with Lintel, which isn't installed."));
        m_listingSheets = false;
        emit listingSheetsChanged();
        process->deleteLater();
    });
    connect(process, &QProcess::finished, this, [this, process, code, file](int exitCode, QProcess::ExitStatus status) {
        process->deleteLater();
        m_listingSheets = false;
        emit listingSheetsChanged();
        if (status != QProcess::NormalExit || exitCode != 0) {
            const QString message = status == QProcess::CrashExit
                                        ? tr("Lintel took too long")
                                        : QString::fromLocal8Bit(process->readAllStandardError()).trimmed();
            reportError(tr("Lintel could not read %1: %2").arg(QFileInfo(file).fileName(), message));
            return;
        }
        QStringList sheets;
        const QJsonArray list = QJsonDocument::fromJson(process->readAllStandardOutput()).object()["sheets"].toArray();
        for (const QJsonValue &value : list) {
            const QJsonObject sheet = value.toObject();
            const QString label = sheet["label"].toString();
            sheets.append(label.isEmpty() ? QString::number(sheet["number"].toInt()) : label);
        }
        if (sheets.isEmpty()) {
            reportError(tr("%1 has no sheets.").arg(QFileInfo(file).fileName()));
            return;
        }
        emit sheetsListed(code, file, sheets);
    });
    // A hung lintel must not leave the spinner up for the rest of the session.
    QTimer::singleShot(20000, process, [process] {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
    process->start(m_lintel, {"sheets", file, "--json"});
}

void Backend::addSheetLink(const QString &code, const QString &file, const QString &sheet) {
    const QString stored = portablePath(file);
    const QString resolved = resolvePath(stored);
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item || sheet.isEmpty() || stored.isEmpty())
            return false;
        for (const SheetLink &link : item->sheets)
            if (resolvePath(link.file) == resolved && link.sheet == sheet)
                return false;
        item->sheets.append({stored, sheet});
        return true;
    });
}

void Backend::removeSheetLink(const QString &code, int index) {
    change([&](Project &project) {
        Item *item = find(project, code);
        if (!item || index < 0 || index >= item->sheets.size())
            return false;
        item->sheets.removeAt(index);
        return true;
    });
}

void Backend::probeLintel() {
    if (m_lintelJumps >= 0 || m_lintelProbe)
        return;
    auto *process = new QProcess(this);
    m_lintelProbe = process;
    connect(process, &QProcess::finished, this, [this, process](int, QProcess::ExitStatus status) {
        // A missing lintel is not "doesn't support --sheet": installing it
        // later in this session should still be able to jump to the sheet.
        if (status == QProcess::NormalExit)
            m_lintelJumps = process->readAllStandardOutput().contains("--sheet")
                                    || process->readAllStandardError().contains("--sheet")
                                ? 1
                                : 0;
        process->deleteLater();
        if (m_lintelProbe == process)
            m_lintelProbe = nullptr;
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        process->deleteLater();
        if (m_lintelProbe == process)
            m_lintelProbe = nullptr;
    });
    QTimer::singleShot(3000, process, [process] {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
    process->start(m_lintel, {"open", "--help"});
}

void Backend::openSheet(const QString &file, const QString &sheet) {
    const QString path = resolvePath(file);
    if (!QFileInfo::exists(path)) {
        reportError(tr("%1 isn't there any more.").arg(path));
        return;
    }
    // Ask once, off the UI thread. Until the answer arrives, open the set;
    // the next open jumps to the sheet if this Lintel knows how.
    if (m_lintelJumps < 0)
        probeLintel();
    QStringList arguments{"open"};
    if (m_lintelJumps == 1 && !sheet.isEmpty())
        arguments << "--sheet" << sheet;
    arguments << path;
    if (!QProcess::startDetached(m_lintel, arguments))
        reportError(tr("Joist opens drawing sets with Lintel, which isn't installed."));
}

// Exports --------------------------------------------------------------------

void Backend::exportLog(const QString &kind) {
    if (!hasProject() || !m_picker)
        return;
    m_pendingExport = kind;
    const QString folder = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    m_picker->savePdf(QUrl::fromLocalFile(QDir(folder).filePath(PdfExport::suggestedName(m_project, kind, today()))),
                      tr("Export to PDF"));
}

void Backend::exportForm(const QString &code) {
    const int index = m_project.indexOf(code);
    if (index < 0 || !m_picker)
        return;
    m_pendingExport = code;
    const QString folder = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    m_picker->savePdf(
        QUrl::fromLocalFile(QDir(folder).filePath(PdfExport::suggestedName(m_project, m_project.items[index]))),
        tr("Export to PDF"));
}

void Backend::saveTo(const QUrl &url) {
    const QString kind = m_pendingExport;
    m_pendingExport.clear();
    QString path = url.toLocalFile();
    if (kind.isEmpty() || path.isEmpty())
        return;
    if (!path.endsWith(".pdf", Qt::CaseInsensitive))
        path += ".pdf";
    QString error;
    bool written;
    if (kind == "rfi" || kind == "submittal" || kind == "board") {
        written = PdfExport::writeLog(m_project, kind, today(), path, &error);
    } else {
        const int index = m_project.indexOf(kind);
        if (index < 0)
            return;
        written = PdfExport::writeForm(m_project, m_project.items[index], today(), path, &error);
    }
    if (written)
        emit exported(path);
    else
        reportError(error);
}

// Errors and notifications ---------------------------------------------------

void Backend::reportError(const QString &message) {
    if (m_error != message) {
        m_error = message;
        emit errorChanged();
    }
}

void Backend::clearError() { reportError({}); }

void Backend::checkOverdue() {
    if (!m_notifier)
        return;
    QString error;
    if (!m_notifier->notify(Notifier::overdueItems(ProjectStore::files(m_directory), today()), today(), &error))
        reportError(error);
}
