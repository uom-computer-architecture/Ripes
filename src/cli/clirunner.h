#pragma once

#include "clioptions.h"
#include <QJsonObject>
#include <QObject>
#include <memory>
#include <tuple>

namespace Ripes {

class CacheSim;
class L1CacheShim;

/// The CLIRunner class is used to run Ripes in CLI mode.
/// Based on a CLIModeOptions struct, it will run the appropriate combination
/// of source processing (assembler/compiler/...), processor model execution
/// as well as telemetry gathering and reporting.
class CLIRunner : public QObject {
  Q_OBJECT
public:
  CLIRunner(const CLIModeOptions &options);
  ~CLIRunner() override;

  /// Runs the CLI mode.
  int run();

private:
  int validateInstructionRequirement();
  int prepareCheckpoints();
  void captureCheckpoint(AInt pc);
  QVariantMap checkpointReport() const;
  struct Checkpoint {
    QString name;
    std::optional<AInt> pc;
    uint64_t visit = 1;
    uint64_t seen = 0;
    QString state = "missing_marker";
    std::vector<std::tuple<QString, AInt, unsigned>> dumps;
    QVariantMap memory;
  };
  std::vector<Checkpoint> m_checkpoints;
  QVariantMap instructionRequirement() const;

  /// Process the provided source file (assembling, compiling, loading, ...)
  int processInput();

  /// Applies --datainit memory writes. Must run after processInput() (so
  /// symbols are resolvable) and before runModel().
  int applyDataInit();

  /// Runs the processor model until the program is finished.
  int runModel();

  /// Prints requested telemetry to the console/output file.
  int postRun();

  /// Reports a run that stopped before telemetry could be gathered. With
  /// --json the result is written where postRun() would have written, so a
  /// caller always gets a machine-readable outcome instead of having to parse
  /// the console text. Always returns 1.
  int fail(QJsonObject result);
  void info(QString msg, bool alwaysPrint = false, bool header = false,
            const QString &prefix = "INFO") const;
  void error(const QString &msg);

  /// Instantiates L1 instruction/data cache simulators and wires them into the
  /// processor, mirroring the GUI cache tab. Used when --cache is requested.
  void setupCaches();

  CLIModeOptions m_options;

  // L1 cache simulation state (only populated when --cache is set). The shims
  // connect to ProcessorHandler::processorClocked and drive the cache sims in
  // lockstep with the processor.
  std::unique_ptr<L1CacheShim> m_l1iShim;
  std::unique_ptr<L1CacheShim> m_l1dShim;
  std::shared_ptr<CacheSim> m_l1iCache;
  std::shared_ptr<CacheSim> m_l1dCache;
};

} // namespace Ripes
