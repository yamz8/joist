#include "cli.h"

#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdio>

#include "backend.h"
#include "notifier.h"
#include "pdfexport.h"
#include "project.h"

namespace {

void print(FILE *stream, const QString &text) { fprintf(stream, "%s\n", qPrintable(text)); }
void print(const QJsonValue &value) {
    fputs((value.isArray() ? QJsonDocument(value.toArray()) : QJsonDocument(value.toObject())).toJson().constData(),
          stdout);
}

int fail(const QString &message) {
    print(stderr, message);
    return 1;
}

struct Command {
    QCommandLineParser parser;
    Command(const QString &name, const QString &description, const QStringList &arguments = {}) {
        parser.setApplicationDescription(description);
        parser.addHelpOption();
        parser.addPositionalArgument(name, description, name);
        for (const QString &argument : arguments)
            parser.addPositionalArgument(argument, argument, "<" + argument + ">");
    }
    void json() { parser.addOption({"json", "Print the result as JSON"}); }
    void project() {
        parser.addOption({{"p", "project"}, "The project, by name, number, or file; needed when there are several",
                          "project"});
    }
    bool wantsJson() const { return parser.isSet("json"); }
    QString argument(int index) const { return parser.positionalArguments().value(index + 1); }
};

// The named project, or the only one there is, opened in the backend.
bool openProject(Backend &backend, const Command &command) {
    const QString directory = ProjectStore::defaultDirectory();
    const QString name = command.parser.value("project");
    QString path;
    if (!name.isEmpty()) {
        path = ProjectStore::find(directory, name);
        if (path.isEmpty())
            return fail(QString("No single project matches \"%1\". joist projects lists them.").arg(name)), false;
    } else {
        const QStringList files = ProjectStore::files(directory);
        if (files.isEmpty())
            return fail("There are no projects yet. Make one with: joist new <name>"), false;
        if (files.size() > 1)
            return fail("There are several projects; name one with --project. joist projects lists them."), false;
        path = files.first();
    }
    if (!backend.openProject(path, false))
        return fail(backend.error()), false;
    return true;
}

// The party as the team spells it, or empty with an error.
QString party(const Backend &backend, const QString &name) {
    for (const QString &party : backend.parties())
        if (party.compare(name, Qt::CaseInsensitive) == 0)
            return party;
    fail(QString("%1 isn't on the team: %2.").arg(name, backend.parties().join(", ")));
    return {};
}

QString code(const Backend &backend, const QString &code) {
    const int index = backend.project().indexOf(code);
    if (index < 0) {
        fail(QString("There is no %1. Write RFI-3 or SUB-12.").arg(code));
        return {};
    }
    return backend.project().items[index].code();
}

QJsonObject itemJson(const Item &item, const QDate &today) {
    QJsonObject object = item.toJson();
    object.insert("code", item.code());
    object.insert("open", item.isOpen());
    object.insert("overdue", item.isOverdue(today));
    if (item.isOpen() && item.due.isValid())
        object.insert("daysLeft", int(today.daysTo(item.due)));
    return object;
}

QString itemLine(const Item &item, const QDate &today) {
    QString state;
    if (!item.isOpen())
        state = "closed, " + item.action;
    else if (item.isOverdue(today))
        state = QString("%1, %2 days overdue").arg(item.ballInCourt).arg(item.due.daysTo(today));
    else
        state = QString("%1, due %2").arg(item.ballInCourt, item.due.toString(Qt::ISODate));
    return QString("%1\t%2\t%3").arg(item.code(), state, item.title);
}

int printItem(const Backend &backend, const QString &itemCode, bool json) {
    const Item &item = backend.project().items[backend.project().indexOf(itemCode)];
    if (json)
        print(itemJson(item, backend.today()));
    else
        print(stdout, itemLine(item, backend.today()));
    return 0;
}

int projects(const QStringList &arguments) {
    Command command("projects", "List the projects.");
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (command.wantsJson()) {
        print(QJsonArray::fromVariantList(backend.projects()));
        return 0;
    }
    for (const QVariant &value : backend.projects()) {
        const QVariantMap project = value.toMap();
        print(stdout, QString("%1\t%2\t%3 open, %4 overdue\t%5")
                          .arg(project["number"].toString(), project["name"].toString())
                          .arg(project["open"].toInt()).arg(project["overdue"].toInt())
                          .arg(project["file"].toString()));
    }
    return 0;
}

int create(const QStringList &arguments) {
    Command command("new", "Start a project.", {"name"});
    command.parser.addOption({{"n", "number"}, "The project number", "number"});
    command.parser.addOption({"party", "A party on the team, in order: who raises items first, who answers second. "
                                       "Repeat for each; Contractor, Architect, Owner by default", "party"});
    command.json();
    command.parser.process(arguments);
    const QStringList parties = command.parser.values("party");
    for (const QString &party : parties)
        if (party.trimmed().isEmpty())
            return fail("A party needs a name.");
    Backend backend(nullptr);
    if (!backend.createProject(command.argument(0), command.parser.value("number"), parties))
        return fail(backend.error());
    if (command.wantsJson())
        print(QJsonObject{{"file", backend.projectFile()}, {"name", backend.projectName()},
                          {"parties", QJsonArray::fromStringList(backend.parties())}});
    else
        print(stdout, backend.projectFile());
    return 0;
}

int list(const QStringList &arguments) {
    Command command("list", "List a project's RFIs and submittals.");
    command.project();
    command.parser.addOption({{"t", "type"}, "Only rfi or submittal", "type"});
    command.parser.addOption({"open", "Only open items"});
    command.parser.addOption({"overdue", "Only overdue items"});
    command.parser.addOption({"holder", "Only items this party holds", "party"});
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString type = command.parser.value("type");
    if (!type.isEmpty() && !isItemType(type))
        return fail("The type is rfi or submittal.");
    QJsonArray json;
    for (const Item &item : backend.project().items) {
        if ((!type.isEmpty() && item.type != type) || (command.parser.isSet("open") && !item.isOpen())
            || (command.parser.isSet("overdue") && !item.isOverdue(backend.today()))
            || (command.parser.isSet("holder")
                && item.ballInCourt.compare(command.parser.value("holder"), Qt::CaseInsensitive) != 0))
            continue;
        if (command.wantsJson())
            json.append(itemJson(item, backend.today()));
        else
            print(stdout, itemLine(item, backend.today()));
    }
    if (command.wantsJson())
        print(QJsonObject{{"project", backend.projectName()}, {"items", json}});
    return 0;
}

int show(const QStringList &arguments) {
    Command command("show", "Show one item, with its history and linked sheets.", {"item"});
    command.project();
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    if (item.isEmpty())
        return 1;
    if (command.wantsJson())
        return printItem(backend, item, true);
    const Item &found = backend.project().items[backend.project().indexOf(item)];
    print(stdout, itemLine(found, backend.today()));
    if (!found.spec.isEmpty())
        print(stdout, "Spec: " + found.spec);
    if (!found.question.isEmpty())
        print(stdout, "\n" + found.question);
    if (!found.answer.isEmpty())
        print(stdout, "\nAnswer: " + found.answer);
    for (const SheetLink &link : found.sheets)
        print(stdout, QString("Sheet: %1 in %2").arg(link.sheet, link.file));
    for (const Event &event : found.history) {
        QStringList bits{event.action};
        if (event.due.isValid())
            bits << "due " + event.due.toString(Qt::ISODate);
        if (!event.note.isEmpty())
            bits << event.note;
        if (!event.answer.isEmpty())
            bits << event.answer;
        const QString route = !event.from.isEmpty() && !event.to.isEmpty() ? event.from + " -> " + event.to
                            : !event.to.isEmpty()                           ? event.to
                                                                            : event.from;
        print(stdout, QString("%1\t%2\t%3").arg(event.date.toString(Qt::ISODate), route, bits.join(' ').trimmed()));
    }
    return 0;
}

int add(const QStringList &arguments) {
    Command command("add", "Log a new RFI or submittal.", {"type", "title"});
    command.project();
    command.parser.addOption({{"q", "question"}, "The RFI's question, or what the submittal covers", "text"});
    command.parser.addOption({"spec", "Specification section", "section"});
    command.parser.addOption({"from", "Who raises it; the team's first party by default", "party"});
    command.parser.addOption({"to", "Who holds it first; the team's second party by default", "party"});
    command.parser.addOption({"due-in", "Days to answer; the project's usual days by default", "days"});
    command.json();
    command.parser.process(arguments);
    const QString type = command.argument(0);
    if (!isItemType(type))
        return fail("The type is rfi or submittal.");
    if (command.argument(1).trimmed().isEmpty())
        return fail("Give it a title.");
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    QString from, to;
    if (command.parser.isSet("from") && (from = party(backend, command.parser.value("from"))).isEmpty())
        return 1;
    if (command.parser.isSet("to") && (to = party(backend, command.parser.value("to"))).isEmpty())
        return 1;
    int days = -1;
    if (command.parser.isSet("due-in") && !parseDays(command.parser.value("due-in"), &days))
        return fail("--due-in needs a whole number of days, 0 or more.");
    const QString item = backend.addItem(type, command.argument(1), from, to, days);
    if (item.isEmpty())
        return fail(backend.error().isEmpty() ? "Could not add it." : backend.error());
    if (command.parser.isSet("question"))
        backend.setField(item, "question", command.parser.value("question"));
    if (command.parser.isSet("spec"))
        backend.setField(item, "spec", command.parser.value("spec"));
    return printItem(backend, item, command.wantsJson());
}

int pass(const QStringList &arguments) {
    Command command("pass", "Pass an item to another party: the ball is in their court.", {"item", "party"});
    command.project();
    command.parser.addOption({"due-in", "Days they have; the project's usual days by default", "days"});
    command.parser.addOption({"note", "Why, for the history", "text"});
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    const QString to = item.isEmpty() ? QString() : party(backend, command.argument(1));
    if (item.isEmpty() || to.isEmpty())
        return 1;
    if (!backend.item(item)["open"].toBool())
        return fail(item + " is closed. Reopen it first with: joist reopen " + item);
    const QString type = backend.item(item)["type"].toString();
    int days = backend.defaultDays(type);
    if (command.parser.isSet("due-in") && !parseDays(command.parser.value("due-in"), &days))
        return fail("--due-in needs a whole number of days, 0 or more.");
    if (to == backend.item(item)["ballInCourt"].toString())
        return fail(to + " already holds " + item + ".");
    backend.passTo(item, to, days, command.parser.value("note"));
    if (!backend.error().isEmpty())
        return fail(backend.error());
    return printItem(backend, item, command.wantsJson());
}

int close(const QStringList &arguments) {
    Command command("close", "Close an item: answered or withdrawn for an RFI; approved, approved-as-noted, "
                             "rejected, or withdrawn for a submittal. revise-resubmit sends a submittal back as its "
                             "next revision.", {"item", "action"});
    command.project();
    command.parser.addOption({"answer", "The answer, or the review comments", "text"});
    command.parser.addOption({"note", "A note for the history", "text"});
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    if (item.isEmpty())
        return 1;
    const QVariantMap found = backend.item(item);
    const QStringList actions = closingActions(found["type"].toString());
    if (!actions.contains(command.argument(1)))
        return fail(QString("Close %1 as one of: %2.").arg(item, actions.join(", ")));
    if (!found["open"].toBool())
        return fail(item + " is already closed.");
    backend.closeItem(item, command.argument(1),
                      command.parser.isSet("answer") ? command.parser.value("answer") : found["answer"].toString(),
                      command.parser.value("note"));
    if (!backend.error().isEmpty())
        return fail(backend.error());
    return printItem(backend, item, command.wantsJson());
}

int reopen(const QStringList &arguments) {
    Command command("reopen", "Reopen a closed item, back with whoever closed it.", {"item"});
    command.project();
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    if (item.isEmpty())
        return 1;
    if (backend.item(item)["open"].toBool())
        return fail(item + " is open.");
    backend.reopen(item);
    return printItem(backend, item, command.wantsJson());
}

int link(const QStringList &arguments) {
    Command command("link", "Link an item to a sheet in a Lintel drawing set.", {"item", "set.pdf", "sheet"});
    command.project();
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    if (item.isEmpty())
        return 1;
    const QFileInfo set(command.argument(1));
    if (!set.exists())
        return fail(QString("%1 isn't there.").arg(command.argument(1)));
    if (command.argument(2).isEmpty())
        return fail("Name the sheet, such as A-101. lintel sheets set.pdf lists them.");
    backend.addSheetLink(item, set.absoluteFilePath(), command.argument(2));
    if (!backend.error().isEmpty())
        return fail(backend.error());
    return printItem(backend, item, command.wantsJson());
}

int exportPdf(const QStringList &arguments) {
    Command command("export", "Export a log (rfi, submittal), the ball-in-court report (board), or one item's form "
                              "(RFI-3) as PDF.", {"what"});
    command.project();
    command.parser.addOption({{"o", "output"}, "The PDF to write", "file.pdf"});
    command.json();
    command.parser.process(arguments);
    const QString output = command.parser.value("output");
    if (output.isEmpty())
        return fail("Say where to write it with -o file.pdf.");
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString what = command.argument(0);
    QString error;
    bool written;
    if (what == "rfi" || what == "submittal" || what == "board") {
        written = PdfExport::writeLog(backend.project(), what, backend.today(), output, &error);
    } else {
        const QString item = code(backend, what);
        if (item.isEmpty())
            return 1;
        written = PdfExport::writeForm(backend.project(), backend.project().items[backend.project().indexOf(item)],
                                       backend.today(), output, &error);
    }
    if (!written)
        return fail(error);
    if (command.wantsJson())
        print(QJsonObject{{"file", QFileInfo(output).absoluteFilePath()}});
    else
        print(stdout, QFileInfo(output).absoluteFilePath());
    return 0;
}

int notify(const QStringList &arguments) {
    Command command("notify", "Send a desktop notification for each overdue item not yet announced today, across "
                              "every project. The systemd user timer joist-notify.timer runs this.");
    command.parser.addOption({"dry-run", "List what would be announced, and send nothing"});
    command.json();
    command.parser.process(arguments);
    const QDate today = QDate::currentDate();
    Notifier notifier;
    const QList<Overdue> overdue = Notifier::overdueItems(ProjectStore::files(ProjectStore::defaultDirectory()), today);
    const QList<Overdue> pending = notifier.pending(overdue, today);
    if (!command.parser.isSet("dry-run")) {
        QString error;
        if (!notifier.notify(overdue, today, &error))
            return fail(error);
    }
    if (command.wantsJson()) {
        QJsonArray list;
        int late = 0;
        for (const Overdue &item : pending) {
            late += item.daysLate > 0;
            list.append(QJsonObject{{"project", item.project}, {"code", item.code}, {"title", item.title},
                                    {"holder", item.holder}, {"daysLate", item.daysLate}});
        }
        const bool sent = !command.parser.isSet("dry-run");
        // `announced` is empty on a dry run, so a script cannot mistake a
        // preview for a notification that went out. `pending` is what would
        // be announced.
        print(QJsonObject{{"pending", list},
                          {"announced", sent ? list : QJsonArray()},
                          {"sent", sent},
                          {"overdue", late},
                          {"dueToday", int(pending.size()) - late}});
    } else {
        for (const Overdue &item : pending) {
            const QString when = item.daysLate == 0 ? QString("due today")
                                                    : QString("%1 days late").arg(item.daysLate);
            print(stdout, QString("%1\t%2\t%3\t%4").arg(item.project, item.code, item.holder, when));
        }
    }
    return 0;
}

int skill(const QStringList &arguments) {
    Command command("skill", "Print the agent skill, or install it for your coding agents with: skill install.");
    command.parser.addPositionalArgument("install", "Copy to ~/.agents/skills/joist and link into ~/.claude/skills",
                                         "[install]");
    command.parser.process(arguments);
    QFile bundled(":/skill.md");
    if (!bundled.open(QIODevice::ReadOnly))
        return fail("The skill is missing from this build.");
    const QByteArray text = bundled.readAll();
    if (command.argument(0).isEmpty()) {
        fputs(text.constData(), stdout);
        return 0;
    }
    if (command.argument(0) != "install")
        return fail("Use joist skill to print the skill, or joist skill install.");

    const QDir home = QDir::home();
    const QString directory = home.filePath(".agents/skills/joist");
    QFile file(directory + "/SKILL.md");
    if (!QDir().mkpath(directory) || !file.open(QIODevice::WriteOnly) || file.write(text) != text.size())
        return fail("Could not write " + file.fileName());
    file.close();
    const QString link = home.filePath(".claude/skills/joist");
    if (!QFileInfo(link).isSymLink() && !QFileInfo::exists(link)) {
        if (!home.mkpath(".claude/skills") || !QFile::link("../../.agents/skills/joist", link))
            return fail("Could not link " + link);
    }
    print(stdout, "Installed " + file.fileName());
    return 0;
}

int edit(const QStringList &arguments) {
    Command command("edit", "Change an item's subject, question, spec section, or due date.", {"item"});
    command.project();
    command.parser.addOption({"title", "The subject", "text"});
    command.parser.addOption({{"q", "question"}, "The RFI's question, or what the submittal covers", "text"});
    command.parser.addOption({"spec", "Specification section", "section"});
    command.parser.addOption({"due", "Due date, as YYYY-MM-DD", "date"});
    command.json();
    command.parser.process(arguments);
    if (!command.parser.isSet("title") && !command.parser.isSet("question") && !command.parser.isSet("spec")
        && !command.parser.isSet("due"))
        return fail("Name what to change: --title, --question, --spec, or --due.");
    if (command.parser.isSet("due") && !QDate::fromString(command.parser.value("due"), Qt::ISODate).isValid())
        return fail("--due needs a date, as YYYY-MM-DD.");
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    if (item.isEmpty())
        return 1;
    if (command.parser.isSet("title"))
        backend.setField(item, "title", command.parser.value("title").trimmed());
    if (command.parser.isSet("question"))
        backend.setField(item, "question", command.parser.value("question"));
    if (command.parser.isSet("spec"))
        backend.setField(item, "spec", command.parser.value("spec"));
    if (command.parser.isSet("due"))
        backend.setField(item, "due", command.parser.value("due"));
    if (!backend.error().isEmpty())
        return fail(backend.error());
    return printItem(backend, item, command.wantsJson());
}

int removeItem(const QStringList &arguments) {
    Command command("delete", "Delete an item. joist undo brings it back.", {"item"});
    command.project();
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    const QString item = code(backend, command.argument(0));
    if (item.isEmpty())
        return 1;
    backend.deleteItem(item);
    if (!backend.error().isEmpty())
        return fail(backend.error());
    if (command.wantsJson())
        print(QJsonObject{{"deleted", item}});
    else
        print(stdout, "Deleted " + item);
    return 0;
}

int partyCommand(const QStringList &arguments) {
    Command command("party", "Add, remove, or rename a party on the team.", {"add|remove|rename", "name"});
    command.project();
    command.parser.addPositionalArgument("to", "The new name, for rename", "[to]");
    command.json();
    command.parser.process(arguments);
    const QString action = command.argument(0);
    if (action != "add" && action != "remove" && action != "rename")
        return fail("Use party add, party remove, or party rename.");
    if (command.argument(1).trimmed().isEmpty())
        return fail("Name the party.");
    if (action == "rename" && command.argument(2).trimmed().isEmpty())
        return fail("Name what to rename it to.");
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    bool ok = false;
    if (action == "add")
        ok = backend.addParty(command.argument(1));
    else if (action == "remove") {
        const QString name = party(backend, command.argument(1));
        if (name.isEmpty())
            return 1;
        ok = backend.removeParty(name);
    } else {
        const QString name = party(backend, command.argument(1));
        if (name.isEmpty())
            return 1;
        ok = backend.renameParty(name, command.argument(2));
    }
    if (!ok)
        return fail(backend.error().isEmpty() ? "Could not change the team." : backend.error());
    if (command.wantsJson())
        print(QJsonObject{{"parties", QJsonArray::fromStringList(backend.parties())}});
    else
        print(stdout, backend.parties().join(", "));
    return 0;
}

int days(const QStringList &arguments) {
    Command command("days", "Show or set how many days a new RFI, a new submittal, and a resubmittal get.");
    command.project();
    command.parser.addOption({"rfi", "Days for a new RFI", "days"});
    command.parser.addOption({"submittal", "Days for a new submittal", "days"});
    command.parser.addOption({"resubmit", "Days to send a revision back", "days"});
    command.json();
    command.parser.process(arguments);
    auto read = [](const QCommandLineParser &parser, const QString &name, int *value) {
        if (!parser.isSet(name))
            return true;
        if (!parseDays(parser.value(name), value) || *value > 365)
            return fail("--" + name + " needs a whole number of days, 0 to 365."), false;
        return true;
    };
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    int rfi = backend.rfiDays(), submittal = backend.submittalDays(), resubmit = backend.resubmitDays();
    if (!read(command.parser, "rfi", &rfi) || !read(command.parser, "submittal", &submittal)
        || !read(command.parser, "resubmit", &resubmit))
        return 1;
    if (command.parser.isSet("rfi") || command.parser.isSet("submittal") || command.parser.isSet("resubmit"))
        backend.setDefaultDays(rfi, submittal, resubmit);
    if (!backend.error().isEmpty())
        return fail(backend.error());
    if (command.wantsJson())
        print(QJsonObject{{"rfi", backend.rfiDays()},
                          {"submittal", backend.submittalDays()},
                          {"resubmit", backend.resubmitDays()}});
    else
        print(stdout, QString("rfi %1, submittal %2, resubmit %3")
                          .arg(backend.rfiDays()).arg(backend.submittalDays()).arg(backend.resubmitDays()));
    return 0;
}

int undoCommand(const QStringList &arguments, bool redo) {
    Command command(redo ? "redo" : "undo", redo ? "Redo the last undone change." : "Undo the last change.");
    command.project();
    command.json();
    command.parser.process(arguments);
    Backend backend(nullptr);
    if (!openProject(backend, command))
        return 1;
    if (!redo && !backend.canUndo())
        return fail("Nothing to undo.");
    if (redo && !backend.canRedo())
        return fail("Nothing to redo.");
    if (redo)
        backend.redo();
    else
        backend.undo();
    if (!backend.error().isEmpty())
        return fail(backend.error());
    if (command.wantsJson())
        print(QJsonObject{{"canUndo", backend.canUndo()}, {"canRedo", backend.canRedo()}});
    else
        print(stdout, redo ? "Redone." : "Undone.");
    return 0;
}

} // namespace

QString cliSummary() {
    return "Commands:\n"
           "  open [project]                    Open the window\n"
           "  projects                          List the projects\n"
           "  new <name> [-n number]            Start a project\n"
           "  list [--open] [--overdue]         List RFIs and submittals\n"
           "  show <item>                       One item, its history and sheets\n"
           "  add <rfi|submittal> <title>       Log a new item\n"
           "  edit <item> [--title ...]         Change the subject, question, spec, or due date\n"
           "  pass <item> <party>               Put the ball in their court\n"
           "  close <item> <action>             Answer, approve, reject, or withdraw\n"
           "  reopen <item>                     Reopen a closed item\n"
           "  delete <item>                     Delete an item\n"
           "  party add|remove|rename <name>    Change the team\n"
           "  days [--rfi N] [--submittal N]    Usual days, and days to resubmit\n"
           "  link <item> <set.pdf> <sheet>     Link a Lintel drawing sheet\n"
           "  export <rfi|submittal|board|item> -o file.pdf\n"
           "  notify                            Announce overdue items\n"
           "  undo, redo                        Undo or redo the last change\n"
           "  skill [install]                   Print the skill for coding agents, or install it\n"
           "\nMost take --json and --project. joist <command> --help says more.";
}

bool isCliCommand(const QString &word) {
    return QStringList{"projects", "new",   "list", "show",   "add",  "edit",   "pass", "close",
                       "reopen",   "delete", "party", "days", "link", "export", "notify", "undo",
                       "redo",     "skill", "help"}
        .contains(word);
}

Invocation classifyInvocation(const QString &word) {
    if (word.isEmpty() || isCliCommand(word))
        return Invocation::Command;
    if (word == "open" || word.startsWith('-'))
        return Invocation::Window;
    ProjectStore::Match match = ProjectStore::Match::None;
    ProjectStore::find(ProjectStore::defaultDirectory(), word, &match);
    // An ambiguous name still opens the window, which says so. A word that
    // matches nothing is a typo, not a project.
    return match == ProjectStore::Match::None ? Invocation::Unknown : Invocation::Window;
}

int runCli(const QStringList &arguments) {
    const QString command = arguments.value(1);
    return command == "projects" ? projects(arguments)
         : command == "new"      ? create(arguments)
         : command == "list"     ? list(arguments)
         : command == "show"     ? show(arguments)
         : command == "add"      ? add(arguments)
         : command == "edit"     ? edit(arguments)
         : command == "pass"     ? pass(arguments)
         : command == "close"    ? close(arguments)
         : command == "reopen"   ? reopen(arguments)
         : command == "delete"   ? removeItem(arguments)
         : command == "party"    ? partyCommand(arguments)
         : command == "days"     ? days(arguments)
         : command == "link"     ? link(arguments)
         : command == "export"   ? exportPdf(arguments)
         : command == "notify"   ? notify(arguments)
         : command == "undo"     ? undoCommand(arguments, false)
         : command == "redo"     ? undoCommand(arguments, true)
         : command == "skill"    ? skill(arguments)
         : (print(stdout, "Joist: RFI and submittal logs for construction projects.\n\n" + cliSummary()),
            command.isEmpty() || command == "help" ? 0 : 1);
}
