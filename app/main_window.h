#pragma once
#include "app/measure.h"
#include "app/new_project_dialog.h"
#include "app/packs.h"
#include "app/register_panel.h"
#include "app/traffic_panel.h"
#include "probe/faults.h"
#include "probe/rtt.h"
#include "app/profile.h"
#include "app/swo_dialog.h"
#include "probe/core_file.h"
#include "app/task_load.h"
#include "probe/stages.h"
#include "app/history.h"
#include "app/event_log.h"
#include "app/recording.h"
#include "app/expression.h"
#include "app/breakpoint_panel.h"
#include "probe/gdb_server.h"
#include "probe/live_sampler.h"
#include "probe/rtos.h"
#include "probe/source_lines.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QTimer>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <future>
#include <memory>

class CodeLists;
class LogPanel;
class MainArea;
class CpuPanel;
class DisassemblyPanel;
class MemoryPanel;
class TerminalPanel;
class EventPanel;
class ProfilePanel;
class Debugger;
class FaultDialog;
class PlotWidget;
class PlotHint;
class ProbeBox;
class SpectrumWidget;
class XyWidget;
class QDir;
class QJsonObject;
class QAction;
class QComboBox;
class QDockWidget;
class QLabel;
class QLineEdit;
class VariablePanel;
class TaskPanel;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow();
    ~MainWindow() override;

    bool openElf(const QString &path, bool quiet = false);
    // More programs in the same target, such as a bootloader. They are remembered for the one
    // that is open, which stays the one that plots, tasks and streams come from.
    bool addProgram(const QString &path, bool quiet = false);
    void removeProgram(const QString &path);
    QStringList programs() const; // the one that is open first
    // Whose variables and definitions are shown. Follows the core when that halts.
    void showProgram(const QString &path);
    QString shownProgram() const { return m_shown ? m_shown->path : m_elfPath; }
    // The program whose code the core is in, as far as that is known.
    QString runningProgram() const { return m_running; }
    void setSwo(const SwoSettings &settings);
    // Plots each write to this variable of 1, 2 or 4 bytes, which the chip sends through SWO if that is on.
    bool setTraced(const QString &path, bool on, QString *error = nullptr);
    QStringList tracedNames() const;
    const History &writes(size_t i) const { return m_writes[i]; }
    FaultDialog *faultDialog() const { return m_faultDialog; }
    void setCatchFaults(bool on) { m_catchFaults->setChecked(on); } // halt at faults, while GDB is there
    void setCatchResets(bool on); // halt when something else resets the target
    void setProgramAll(bool on); // whether program() writes the others too
    // Ticks a variable by its path, such as "motor.gains.kp". Returns false if it
    // cannot be plotted. Also takes an expression, and `error` says what is wrong with it.
    bool setPlotted(const QString &name, bool on, QString *error = nullptr);
    QLineEdit *expression() const { return m_expression; }
    class ExpressionList *expressions() const { return m_expressionList; }
    const EventLog &events() const { return m_eventLog; }
    EventPanel *eventPanel() const { return m_eventPanel; }
    void start(bool pinReset = false);
    // Lets a halted core run, unless it is to be left as it is.
    void stop(bool leaveHalted = false);
    // The same for the user, who is asked what to do with a halted core. Returns false if it is
    // to stay connected after all.
    bool askStop();

    // Keeps what the halted target holds in a file. It takes a moment, see savingSnapshot().
    bool saveSnapshot(const QString &path);
    bool savingSnapshot() const { return m_capturing != nullptr; }
    // Shows such a file in place of a target, until stop(). Opens its program too.
    bool openSnapshot(const QString &path);
    const QString &snapshotError() const { return m_snapshotError; } // of the last time

    // Keeps the open programs and how the window is set up for them in a file, and goes back to that.
    bool saveProject(const QString &path, QString *error = nullptr);
    bool openProject(const QString &path);
    void askNewProject();
    bool newProject(const NewProjectDialog::Setup &setup, QString *error = nullptr); // writes it and opens it
    // Holds the plot when a plotted variable crosses a level. Without a setup it no longer does.
    void setTrigger(const std::optional<Trigger::Setup> &setup);
    void clearPlot(); // forgets the samples so far, and goes on
    void setProjectPath(const QString &path); // what Save writes to
    const QString &projectPath() const { return m_projectPath; }
    // Takes the registers from this file instead of the chip's pack. Empty: from the pack.
    void setSvdFile(const QString &path);
    QString svdFile() const;

    // Lets scripts of this user control the window. Returns whether they can now.
    bool allowScripts(bool on);

    // What start() connects to. The address is for a GDB server, as HOST:PORT.
    void setEndpoint(probe::Endpoint::Kind kind, const QString &address = {});
    // Lets GDB connect to this program. Port 0 picks a free one. Returns the port, or 0 if
    // it cannot be used.
    uint16_t serveGdb(bool on, uint16_t port = kGdbPort);
    static constexpr uint16_t kGdbPort = 3334; // one up from OpenOCD and pyOCD
    // Halts, or continues if it is halted.
    void toggleHalt();
    // Puts the program on the target, and asks for the chip if it has to know. Again to cancel.
    void program();
    bool programming() const { return m_programming != nullptr; }
    // For the program that is open. program() does not ask then.
    void setChip(const Chip &chip);
    void setStopAtMain(bool on);
    const QString &programError() const { return m_programError; } // of the last time
    Debugger *debugger() const { return m_debugger; }
    void showSource(bool on);

    // Follows a stream by name, or none if `name` is empty. `format` is for RTT buffers whose
    // name does not describe their data.
    bool setStream(const QString &name, const QString &format = {});
    // Saves the samples from time `from` to `to`. A stream goes to a second file, as its
    // samples have their own times. On failure, `error` says why.
    bool exportCsv(const QString &path, double from, double to, QString *error = nullptr);

    const History &history() const { return m_history; }
    const History &streamHistory() const { return m_streamHistory; }
    probe::LiveSampler::Status status() const { return m_sampler.status(); }
    VariablePanel *variables() const { return m_variables; }
    VariablePanel *watch() const { return m_watch; }
    RegisterPanel *registers() const { return m_registers; }
    static constexpr size_t kMemories = probe::LiveSampler::kRefreshers;
    MemoryPanel *memory(size_t i = 0) const { return m_memories[i]; }
    DisassemblyPanel *disassembly() const { return m_disassembly; }
    CpuPanel *cpu() const { return m_cpu; }
    TerminalPanel *terminal() const { return m_terminal; }
    ProfilePanel *profile() const { return m_profilePanel; }
    TrafficPanel *traffic() const { return m_traffic; }
    void showMemory(const QString &expression); // opens the panel
    probe::LiveSampler &sampler() { return m_sampler; }
    TaskPanel *tasks() const { return m_tasks; }
    // Adds a variable, or a part of one, to the watch list or takes it off again.
    bool setWatched(const QString &path, bool on);
    CodeLists *codeLists() const { return m_code; }
    MainArea *area() const { return m_area; }
    PlotWidget *plot() const { return m_plot; }
    SpectrumWidget *spectrum() const { return m_spectrum; }
    XyWidget *xy() const { return m_xy; }
    const History &taskHistory() const { return m_taskHistory; }
    double sampleRate() const { return m_rate; }
    // How many samples per second the plot keeps, or 0 for all. Everything else gets all of them.
    void setPlotRate(double perSecond);
    double plotRate() const { return m_plotRate; }

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    void tick();
    bool select(const probe::Variable &variable, bool on);
    void applySelection();
    void showMarks();
    void updateLanes();
    void streamChosen();
    void setStreamChannels(const std::vector<probe::Variable> &channels);
    int freeSlot() const;
    void askExport(bool visibleOnly);
    void setHexadecimal(const QString &path, bool on);
    void fillWatch();
    void saveDisplay();
    void updateValues(const probe::LiveSampler::Status &status);
    void writeValue(const probe::Edit &edit);
    void showStatus(const probe::LiveSampler::Status &status);
    void setUpPlotHint(QAction *open, QAction *project, QAction *snapshot, QAction *find);
    void showPlotHint(const probe::LiveSampler::Status &status, bool recorded);
    void updateGdb(); // starts or ends it, depending on what is shown
    void updateTimeline(); // starts or ends sampling the running task
    void updateLoad();
    void updateProfile();
    // What is read from the target, by what it is for.
    TrafficPanel *m_traffic;
    QDockWidget *m_trafficDock;
    std::array<uint64_t, TrafficPanel::Uses> m_read{}, m_readBefore{}; // bytes, of what is not sampled
    std::array<uint32_t, TrafficPanel::Uses> m_asked{};                // the same in the round under way
    std::array<uint32_t, TrafficPanel::Uses> m_perSample{};            // bytes
    uint64_t m_eventBytes = 0, m_streamBytes = 0, m_swoBytes = 0;                 // as last seen
    QElapsedTimer m_trafficTimer;
    bool reads(TrafficPanel::Use use) const; // whether it is switched on
    void updateTraffic(const probe::LiveSampler::Status &status);
    void trafficSwitched();
    CodePlace placeOf(uint32_t address) const; // in any of the programs
    void showTask(const probe::RtosTask &task); // its call stack
    void readLimits(const probe::LiveSampler::Status &status);
    void showEndpoint();
    // Hands run control to the source debugger's GDB, which halts the core for a moment.
    bool attachDebugger(bool thenContinue);
    void resetTarget(bool halt);
    bool otherCore() const; // one that core 0 has to start
    std::optional<Chip> chip() const; // for this program, or the last one that was chosen
    std::optional<Chip> askChip();
    void showValueAt(class SourceEdit *edit, const QString &expression, const QPoint &globalPos);
    std::optional<probe::Node> globalNamed(const std::string &expression) const;
    void begin(probe::LiveSampler::Config config); // completes and uses it
    static QByteArray hashOf(const QString &path);
    static QString unpackElf(const probe::CoreFile::Elf &program); // empty if there is no good copy
    bool leaveCopy(); // opens the user's own ELF again. False if that failed
    void askSaveSnapshot();
    void askOpenSnapshot();
    void checkCapture();
    bool refuseInSnapshot(); // and says so
    void beginProgramming();
    void checkProgramming(); // shows how it is going, or how it went
    void request(std::function<void(probe::RunControl &)> f);
    QString faultText() const;
    void showBuiltIns(); // in the breakpoints window
    void setUpFaults();
    void askSwo();
    void updateSwo(const probe::LiveSampler::Status &status);
    QString swoNote(const probe::LiveSampler::Status &status) const; // empty: all is well
    bool swoOn() const { return m_swo.on && reads(TrafficPanel::Swo); }
    bool swoProfile() const { return swoOn() && m_sampler.status().swo == probe::LiveSampler::Status::Swo::Running && m_sampler.status().swoSamples > 0; }
    void updateFault(const probe::LiveSampler::Status &status);
    void showFault(const probe::FaultReport &report, bool withGdb, bool lockedUp);
    QString haltText(const probe::LiveSampler::Status &status);

    History m_history, m_streamHistory;
    // Each write to some variables, through SWO. One history each, as they are written at different times.
    static constexpr size_t kTraced = probe::SwoConfig::kMostTraced;
    std::array<History, kTraced> m_writes{History(size_t(1) << 18), History(size_t(1) << 18), History(size_t(1) << 18), History(size_t(1) << 18)};
    std::vector<const History *> plottedHistories() const;
    std::vector<probe::Variable> m_traced; // as they are in the program
    std::vector<int> m_writeSlots;
    bool m_partTold = false;
    QString m_writesNote;
    QStringList m_ownTraced; // the user's choice, while there is a recording
    static QString eachWrite() { return tr(" (each write)"); } // behind the name of such a line
    void clearTraced();
    void askTraced(const QString &path, bool on);
    void addWrites(const std::vector<probe::LiveSampler::SwoData::Write> &writes);
    History m_codeHistory; // the program counter, while the profile is open
    Profile m_profile{[this](uint32_t address) { return placeOf(address); }};
    ProfilePanel *m_profilePanel;
    QDockWidget *m_profileDock;
    QElapsedTimer m_profileTimer;
    History m_taskHistory; // which task or interrupt ran, at the times of m_history
    static const probe::Variable kActive; // the register that says which interrupt is active
    probe::LiveSampler m_sampler;
    void describeToGdb(); // the tasks and the flash
    std::unique_ptr<probe::GdbServer> m_gdb; // uses the sampler, so it must go first
    std::unique_ptr<probe::GdbServer> m_ownGdb; // for the source debugger
    std::unique_ptr<probe::SourceLines> m_lines;
    bool m_attachTried = false;
    std::deque<std::future<void>> m_requests;
    struct Programming {
        probe::ProgramImage image;
        bool all = false; // of the programs
        bool flash = false; // rather than only RAM
        std::vector<probe::FlashAlgorithm> algorithms;
        probe::AfterProgram after;
        probe::ProgramProgress progress;
        probe::ProgramResult result;
    };
    struct Capturing {
        QString path;
        std::vector<probe::Program::Segment> segments;
        std::vector<probe::CoreFile::Elf> programs;
        std::vector<uint32_t> tasks;
        std::string connection;
        QString chip;
        std::vector<probe::RegisterGroup> registers;
        size_t unreadable = 0; // of those
        QString noRegisters;   // why there are none
        QString hung;          // the peripheral that did it. All the rest is there
        std::optional<Recording> recording; // until it is packed
        QStringList without; // those of `programs` that could not be copied
        probe::CaptureProgress progress;
        probe::CoreFile result;
    };
    std::shared_ptr<Capturing> m_capturing; // shared with the sampler's thread
    std::future<void> m_captured;
    QString m_snapshotError;
    QStringList m_snapshotChanged; // programs that were built again since the one that is shown
    QAction *m_saveSnapshot;
    void showRecording(Recording recording);
    void leaveRecording(); // back to what the user has chosen to plot
    std::optional<Recording> m_recording; // of the snapshot that is or was shown last. Its events are in m_eventLog
    QStringList m_ownPlotted; // the user's choice, while there is a recording
    QString m_elfOrigin; // while a copy from a snapshot is open: where the ELF was
    std::function<bool()> m_hover; // shows the value once it is there, and returns true then
    std::shared_ptr<Programming> m_programming; // shared with the sampler's thread
    std::future<void> m_programmed;             // valid once it has begun
    QString m_programError;
    QDateTime m_elfTime;                        // when the ELF that is open was built
    QByteArray m_elfHash;
    uint32_t m_entry = 0;
    uint32_t m_placePc = 1; // what m_place is for
    QString m_place;
    probe::Program m_program;
    struct Other {
        QString path;
        QDateTime time;
        QByteArray hash;
        probe::Program program;
        std::unique_ptr<probe::SourceLines> lines;
        uint32_t entry = 0;
    };
    static std::unique_ptr<Other> loadOther(const QString &path);
    std::vector<std::unique_ptr<Other>> m_others;
    const Other *m_shown = nullptr; // null: the one that is open
    const probe::Program &shown() const { return m_shown ? m_shown->program : m_program; }
    const probe::Program &programOf(const QString &path) const;
    QString nameOf(const QString &path) const; // short, but not the same for two of them
    void programsChanged(); // after adding or removing one
    void saveOthers() const;
    void fillProgramMenu();
    void tellGdb(); // which programs there are
    uint32_t firstEntry() const; // of what runs after a reset
    void followCore(const probe::LiveSampler::Status &status);
    void followVectors(uint32_t vtor);
    void identify(const std::vector<QString> &paths, uint32_t address);
    void setRunning(const QString &path);
    void showVariables(); // those of shown()
    const probe::SourceLines *linesOfCore() const;
    QStringList mismatches(const probe::LiveSampler::Status &status) const;
    QString askElf(const QString &title);
    std::optional<uint32_t> m_vtor;
    // Samples of a variable mean nothing while a program runs that does not have it.
    static const probe::Variable kVectors;
    void blankOthers(probe::LiveSampler::Batch &batch);
    struct Blanking {
        probe::VariableList variables;
        std::vector<std::vector<QString>> owners; // of each variable
        uint32_t vtor = 1;
        std::vector<char> blank; // while it is that
    };
    Blanking m_blanking;
    // A program need not set VTOR. Then the program counter tells, though not for each sample.
    void checkVectors(uint32_t vtor, uint32_t pc);
    int m_vtorDoubts = 0;
    void checkPlace(uint32_t pc, const probe::LiveSampler::Status &status);
    int m_strays = 0; // how often in a row the core was outside of the programs since connecting, or -1: no longer of interest
    bool m_vtorWrong = false;
    bool m_checkPlaces = true; // see which program is there of those in each other's place
    std::vector<QString> programsWith(uint32_t address) const;
    QString m_running; // empty: not known
    uint32_t m_followedPc = 1; // where the core was halted when it was last looked up
    unsigned m_followedRestarts = 0;
    int m_differs = 0; // times in a row that GDB was at another place after a reset
    bool m_outside = false; // it is halted in none of them
    struct Identify {
        struct Candidate {
            QString path;
            std::vector<probe::Piece> pieces;
            bool there;
        };
        std::vector<Candidate> candidates;
    };
    std::shared_ptr<Identify> m_identify;
    std::future<void> m_identified;
    std::map<QString, bool> m_inTarget; // of those that are in each other's place, which one is there
    QComboBox *m_programBox;
    QMenu *m_openMenu;
    QAction *m_programAll;
    std::unique_ptr<probe::Rtos> m_rtos; // refers to m_program; null if there is none
    QString m_elfPath;
    std::vector<probe::Variable> m_selected;
    std::vector<Expression> m_expressions; // those of m_selected that are
    QLineEdit *m_expression;
    EventLog m_eventLog;
    EventPanel *m_eventPanel;
    QDockWidget *m_eventDock;
    QElapsedTimer m_eventTimer;
    std::shared_ptr<std::vector<std::pair<uint32_t, uint32_t>>> m_handlers; // of interrupts, being read
    std::future<void> m_handlersRead;
    const probe::Program &runningProgramData() const;
    void updateEvents();
    void nameInterrupts();
    std::vector<Expression> m_streamExpressions; // of channels. Plotted while those are there
    bool showStreamLane(const probe::Variable &lane, bool on);
    QStringList m_expressionTexts; // all that are listed, whether plotted or not
    class ExpressionList *m_expressionList;
    void showExpressions();
    void saveExpressions() const;
    void removeExpression(const QString &text);
    void changeExpression(const QString &text);
    QString m_changing; // the expression that the next one replaces
    void plotExpression();
    std::vector<int> m_slots; // colour of each selected variable
    std::vector<probe::StreamSource> m_streams;
    std::vector<probe::Variable> m_streamAll; // channels as sent; the history may hold fewer
    std::vector<int> m_streamSlots;

    Debugger *m_debugger;
    std::vector<QDockWidget *> m_sourceDocks;
    QDockWidget *m_breaksDock;
    std::shared_ptr<BreakpointPanel::Limits> m_limits; // null until asked for
    std::future<void> m_limitsRead;
    VariablePanel *m_variables, *m_watch;
    QDockWidget *m_watchDock;
    QStringList m_watched, m_hexadecimal; // paths
    QElapsedTimer m_valueTimer;
    int m_searches = 0; // reads in a row to find all tasks
    TaskPanel *m_tasks;
    QDockWidget *m_tasksDock;
    std::optional<probe::RtosTask> m_wantedTask; // to be shown once GDB is there
    CountedLoad m_counted;
    void loadRegisters(); // of the chip, if they are to be shown
    void updateRegisters(); // reads those that are not whole words
    void readRegisters(std::vector<std::pair<uint32_t, uint32_t>> all);
    void writeRegister(const RegisterEdit &edit);
    static QStringList riskyRegisters(const QString &chip); // peripherals
    static QStringList keptRegisters(const QString &chip);  // the same, for snapshots
    void busStuck(); // finds out which register it was
    std::optional<uint32_t> m_registerWritten; // since m_registerTimer
    QElapsedTimer m_registerTimer;
    QString m_stuckAt;
    bool m_unlockTold = false;
    QAction *m_pinReset;
    // Text through RTT. The watcher tells when there is some, and only then it is fetched.
    TerminalPanel *m_terminal;
    QDockWidget *m_terminalDock;
    uint32_t rttAddress() const; // in the program that runs, or 0
    void addRttWords(std::vector<uint32_t> &words) const;
    void checkRtt(const probe::Snapshot &snapshot);
    void finishRtt(); // takes in what has arrived
    void sendRtt(const QByteArray &bytes);
    struct RttRead {
        std::optional<probe::RttChannels> channels; // if those were asked for
        probe::Bytes data;
        size_t sent = 0;
        bool changed = false; // the firmware has set it up anew
    };
    std::optional<probe::RttChannels> m_rtt;
    uint32_t m_rttAt = 0; // whose they are
    QByteArray m_rttOut;  // still to be sent
    std::shared_ptr<RttRead> m_rttRead;
    std::future<void> m_rttReading;
    bool m_rttBusy = false; // look again soon
    int m_rttKept = -1; // the channel whose text was taken from a snapshot
    double m_rttTime = 0;
    RegisterPanel *m_registers;
    uint32_t addressOf(const QString &expression); // throws if there is none
    std::array<MemoryPanel *, kMemories> m_memories;
    std::array<QDockWidget *, kMemories> m_memoryDocks;
    size_t m_memoryUsed = 0; // the one that had the focus last
    void updateMemory(bool live);
    DisassemblyPanel *m_disassembly;
    CpuPanel *m_cpu;
    QDockWidget *m_disassemblyDock, *m_cpuDock;
    QDockWidget *m_registersDock;
    std::optional<Chip> m_registersOf; // whose are shown, or being read
    std::future<std::shared_ptr<const RegisterMap>> m_registersLoading;
    QTimer m_registersTimer; // while that goes on
    struct SmallRead {
        std::vector<std::pair<uint32_t, uint32_t>> all; // address and size
        std::vector<std::optional<uint32_t>> values;
    };
    std::deque<std::pair<std::shared_ptr<SmallRead>, std::future<void>>> m_smallReads;
    QElapsedTimer m_smallTimer;
    QElapsedTimer m_tasksTimer, m_loadTimer, m_countTimer;
    std::set<uint32_t> m_ran;             // tasks that ran at all, for the timeline
    std::map<uint32_t, probe::RtosTask> m_seen; // as last known, even if they are gone
    SwoSettings m_swo = SwoSettings::load();
    bool m_riscv = false; // the cores of the last connection
    bool m_swoProfile = false; // so the program counter need not be read
    bool m_swoEvents = false;  // they come from there, as the firmware does not use SystemView
    QElapsedTimer m_swoSilent; // since there was something
    uint64_t m_swoSeen = 0;
    FaultDialog *m_faultDialog;
    QAction *m_explainFault;
    QElapsedTimer m_faultSince;    // valid while there is a fault
    bool m_faultWanted = false;    // the dialog is to open, once everything is there
    QString m_faultKey;            // what the report is of
    std::shared_ptr<probe::FaultReport> m_faultReport;
    std::future<void> m_faultRead;
    CodePlace m_faultPlace;
    unsigned m_taskRounds = 0, m_taskRoundsBefore = 0; // updates of m_rtos, and as of the last fault
    QString m_riscvFault; // the same for a RISC-V core that is halted at a fault
    QString m_fault; // what is wrong while the core is in a fault handler, or else empty
    bool m_tasksAsked = false; // whether the round under way is for the tasks as well
    PlotWidget *m_plot;
    PlotHint *m_plotHint = nullptr;
    CodeLists *m_code; // functions and files
    MainArea *m_area; // the plot and the source
    SpectrumWidget *m_spectrum;
    XyWidget *m_xy;
    void refreshXy(bool force);
    QAction *m_run, *m_pause, *m_exportView, *m_exportAll;
    QAction *m_sourceAction, *m_stepOver, *m_stepInto, *m_stepOut, *m_toggleBreak;
    class QToolButton *m_resetButton;
    QAction *m_programAction, *m_chipAction, *m_stopAtMain;
    QAction *m_halt, *m_step, *m_reset, *m_resetHalt, *m_catchResets, *m_catchFaults, *m_serve, *m_addressAction, *m_probeAction, *m_clockAction, *m_coreAction, *m_clockLabel;
    QComboBox *m_kind;
    ProbeBox *m_probe;
    QLineEdit *m_address;
    QComboBox *m_clock, *m_core, *m_span, *m_stream;
    QLineEdit *m_streamFormat;
    QAction *m_streamAction;
    QLabel *m_state, *m_warning;
    static constexpr int kLayout = 7; // of the docks, for saveState()
    QString m_projectPath;
    struct Scripts; // see window_scripts.cpp
    std::shared_ptr<Scripts> m_scripts; // shared only as its type is not known here
    QAction *m_allowScripts;
    QLabel *m_scriptNote;
    bool m_scripted = false;   // a script is in control, and GDB waits until it ends
    bool m_scriptText = false; // and reads the RTT output
    bool m_scriptEvents = false; // and wants events
    std::vector<probe::Variable> m_scriptVariables; // that it records
    std::vector<probe::Variable> m_scriptTraced;    // writes to these as well
    std::optional<probe::AfterProgram> m_programAfter;    // what it wants instead of the user's choice
    std::optional<probe::ProgramResult> m_programResult; // of the last time, if that went well
    void setUpScripts();
    void endScripts();
    void giveSamples(const probe::LiveSampler::Batch &batch);
    void giveEvents(const std::vector<probe::TargetEvent> &events);
    void giveWrites(const std::vector<probe::LiveSampler::SwoData::Write> &writes);
    std::vector<probe::SwoConfig::Traced> tracedWith(const std::vector<probe::Variable> &others) const; // and what is plotted
    void collectSamples();
    void letGoOfGdb();
    void saveSettings();
    QJsonObject projectOf(const QDir &folder, const QStringList &programs) const;
    double m_clearedAt = -1; // no marks of resets before that
    QAction *m_clearPlot, *m_markers, *m_statistics, *m_noTrigger;
    void askTrigger(size_t lane);
    void updateTrigger();
    std::unique_ptr<Trigger> m_trigger;
    bool m_triggering = false; // it is what moves the plot
    QStringList plottedNames() const;
    void showTitle();
    void askSaveProject(bool anew);
    void askOpenProject();
    void askSvdFile();
    std::optional<Chip> registerChip() const;
    void fillRecentProjects(QMenu *menu);
    void setUpMenus(QAction *openElf, QMenu *programs, QMenu *machine, QAction *find);
    LogPanel *m_log = nullptr;
    QDockWidget *m_logDock = nullptr;
    QString m_loggedHalt;
    QStringList m_loggedWarnings;
    QTimer m_timer;
    QElapsedTimer m_rateTimer;
    uint64_t m_polled = 0, m_rateFrom = 0; // samples
    void fitKept();
    double m_plotRate = 0; // as chosen: 0 for all
    Thinner m_thinner;
    QActionGroup *m_plotRates;
    double m_rate = 0;
};
