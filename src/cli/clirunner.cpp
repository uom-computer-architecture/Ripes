#include "clirunner.h"
#include "cachesim/cachesim.h"
#include "cachesim/l1cacheshim.h"
#include "ccmanager.h"
#include "instructionrequirement.h"
#include "io/iomanager.h"
#include "loaddialog.h"
#include "processorhandler.h"
#include "programutilities.h"
#include "radix.h"
#include "syscall/systemio.h"
#include "telemetry.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <limits>

namespace Ripes {

/**
 * An extended QVariant-to-string convertion method which handles a special
 * cases such as QVariantMap and QStringList.
 *
 * @param v The QVariant to convert to a string.
 * @returns A string representation of the QVariant.
 */
static QString qVariantToString(QVariant &v) {
  QString def = v.toString();
  if (!def.isEmpty())
    return def;

  if (v.canConvert<QVariantMap>()) {
    QVariantMap map = qvariant_cast<QVariantMap>(v);
    QString out;
    for (auto it : map.toStdMap())
      out += it.first + ": " + qVariantToString(it.second) + "\n";
    return out;
  }
  if (v.canConvert<QStringList>()) {
    QStringList list = qvariant_cast<QStringList>(v);
    return list.join(", ");
  }

  // Fallback will always be to return an empty string (this also applies to
  // cases where the QVariant actually was an empty string!).
  return def;
}

/**
 * Constructor for the CLIRunner class.
 * Initializes the CLI runner for Ripes.
 * It configures the environment based on the provided options and prepares the
 * SystemIO streams for input and output redirection.
 *
 * @param options A struct containing the CLI options for Ripes.
 */
CLIRunner::CLIRunner(const CLIModeOptions &options) : m_options(options) {
  info("Ripes CLI mode", false, true);
  ProcessorHandler::selectProcessor(m_options.proc, m_options.isaExtensions,
                                    m_options.regInit);

  // Optionally instantiate cache simulation so its behaviour/overhead is
  // exercised during the headless run.
  if (m_options.l1iCache || m_options.l1dCache)
    setupCaches();

  // Connect systemIO output to stdout.
  connect(&SystemIO::get(), &SystemIO::doPrint, this, [&](const auto &text) {
    std::cout << text.toStdString();
    std::flush(std::cout);
  });

  // Handle systemIO input in stdin
  SystemIO::setCLIInput();
}

CLIRunner::~CLIRunner() {
  ProcessorHandler::setMemoryCheckpointObserver({});
}

/**
 * Instantiates the requested L1 instruction- and/or data-cache simulators and
 * connects them to the processor, mirroring the wiring performed by the GUI
 * cache tab (CacheTabWidget). Each configured cache is set up from its
 * CachePreset (geometry + policies). The L1CacheShims connect to
 * ProcessorHandler::processorClocked (direct connection) and thus drive the
 * cache simulators in lockstep with the processor during a run. A cache is
 * only created when a configuration for it was provided.
 */
void CLIRunner::setupCaches() {
  if (m_options.l1dCache) {
    m_l1dCache = std::make_shared<CacheSim>(this);
    m_l1dCache->setPreset(*m_options.l1dCache);
    m_l1dShim =
        std::make_unique<L1CacheShim>(L1CacheShim::CacheType::DataCache, this);
    // The CLI --cache option explicitly requests cache statistics, so simulate
    // regardless of whether the selected processor declares a cache interface
    // (e.g. the ISA simulator, whose fast functional model can still yield
    // useful cache statistics for a program).
    m_l1dShim->setRequireCacheInterface(false);
    m_l1dShim->setNextLevelCache(m_l1dCache);
  }

  if (m_options.l1iCache) {
    m_l1iCache = std::make_shared<CacheSim>(this);
    m_l1iCache->setPreset(*m_options.l1iCache);
    m_l1iShim =
        std::make_unique<L1CacheShim>(L1CacheShim::CacheType::InstrCache, this);
    m_l1iShim->setRequireCacheInterface(false);
    m_l1iShim->setNextLevelCache(m_l1iCache);
  }

  // Inject the cache simulators into the cache telemetry so it can report their
  // statistics after the run.
  for (auto &telemetry : m_options.telemetry)
    if (auto *ct = dynamic_cast<CacheTelemetry *>(telemetry.get()))
      ct->setCaches(m_l1iCache, m_l1dCache);
}

/**
 * Main execution method for the CLI runner.
 * Runs the CLI process in three phases: process input, run model, and post-run.
 * Checks after each phase that the execution was successful, and returns 1 if
 * an error occurs during any phase.
 *
 * @return 0 on success, or 1 if an error occurs during any phase.
 */
int CLIRunner::run() {
  if (validateInstructionRequirement())
    return 1;

  if (processInput())
    return 1;

  if (!ProcessorHandler::getProcessor()->retiringInstructions().has_value())
    return fail({{"status", "infrastructure_error"},
                 {"kind", "runtime_observation_unsupported"},
                 {"message", "This processor cannot provide captured instruction observations"}});

  if (applyDataInit())
    return 1;

  if (prepareCheckpoints())
    return 1;

  if (runModel())
    return 1;

  if (postRun())
    return 1;

  return 0;
}

int CLIRunner::prepareCheckpoints() {
  if (m_options.checkpoints.empty())
    return 0;
  auto invalid = [&](const QString &message, bool source = false) {
    return fail({{"status", "input_error"},
                 {"kind", source ? "invalid_checkpoint_source" : "invalid_checkpoint_config"},
                 {"message", message}});
  };
  if (!m_options.jsonOutput || m_options.srcType != SourceType::Assembly)
    return invalid("Checkpoints require --json and assembly source");
  if (m_options.checkpoints.size() > 32)
    return invalid("At most 32 checkpoints may be requested");

  const QRegularExpression request(
      "^([A-Za-z_][A-Za-z0-9_]{0,63})(?:@([1-9][0-9]{0,4}))?=(.+)$");
  const QRegularExpression dump("^([A-Za-z_.$][A-Za-z0-9_.$]*)(?::([1-9][0-9]{0,3}))?$");
  QMap<QString, AInt> symbols;
  const auto program = ProcessorHandler::getProgram();
  for (const auto &[address, symbol] : program->symbols)
    symbols[symbol.v] = address;
  unsigned totalWords = 0;
  for (const auto &spec : m_options.checkpoints) {
    const auto match = request.match(spec);
    if (!match.hasMatch())
      return invalid("Expected checkpoint name[@visit]=label[:words],...");
    Checkpoint checkpoint;
    checkpoint.name = match.captured(1);
    for (const auto &previous : m_checkpoints)
      if (previous.name == checkpoint.name)
        return invalid("Checkpoint requested more than once: " + checkpoint.name);
    if (!match.captured(2).isEmpty())
      checkpoint.visit = match.captured(2).toULongLong();
    if (checkpoint.visit > 10000)
      return invalid("Checkpoint visit must be between 1 and 10000");
    std::set<QString> labels;
    for (const auto &entry : match.captured(3).split(',')) {
      const auto memory = dump.match(entry);
      if (!memory.hasMatch())
        return invalid("Expected checkpoint memory label[:words]");
      const QString label = memory.captured(1);
      const unsigned words = memory.captured(2).isEmpty()
                                 ? 1 : memory.captured(2).toUInt();
      if (words > 256 || (totalWords += words) > 1024)
        return invalid("Checkpoint memory is limited to 256 words per label and 1024 words total");
      if (!labels.insert(label).second)
        return invalid("Repeated checkpoint memory label: " + label);
      if (!symbols.contains(label))
        return fail({{"status", "input_error"}, {"kind", "unknown_symbol"},
                     {"symbol", label}});
      const AInt address = symbols[label];
      const auto maxAddress = ProcessorHandler::currentISA()->bytes() == 4
                                  ? uint64_t{0xffffffff} : std::numeric_limits<uint64_t>::max();
      if (address > maxAddress - (uint64_t{words} * 4 - 1))
        return invalid("Checkpoint memory range overflows the address space");
      checkpoint.dumps.emplace_back(label, address, words);
    }
    m_checkpoints.push_back(std::move(checkpoint));
  }

  QFile source(m_options.src);
  if (!source.open(QIODevice::ReadOnly))
    return invalid("Cannot read checkpoint source");
  const auto lines = QString::fromUtf8(source.readAll()).split('\n');
  const QRegularExpression marker("^\\s*#\\s*@checkpoint\\s+([A-Za-z_][A-Za-z0-9_]{0,63})\\s*$");
  const QRegularExpression markerPrefix("^\\s*#\\s*@checkpoint(?:\\s|$)");
  QMap<QString, unsigned> markers;
  for (qsizetype line = 0; line < lines.size(); ++line) {
    const auto match = marker.match(lines[line]);
    if (!match.hasMatch()) {
      if (markerPrefix.match(lines[line]).hasMatch())
        return invalid("Malformed checkpoint comment on line " + QString::number(line + 1), true);
      continue;
    }
    const auto name = match.captured(1);
    if (markers.contains(name))
      return invalid("Duplicate checkpoint comment: " + name, true);
    markers[name] = unsigned(line);
  }
  for (auto &checkpoint : m_checkpoints) {
    if (!markers.contains(checkpoint.name))
      continue;
    const auto markerLine = markers[checkpoint.name];
    unsigned nextLine = std::numeric_limits<unsigned>::max();
    for (const auto &[pc, mappedLines] : program->sourceMapping)
      for (const auto line : mappedLines)
        if (line > markerLine && line < nextLine)
          nextLine = line;
    for (const auto &[pc, mappedLines] : program->sourceMapping)
      if (mappedLines.contains(nextLine)) {
        if (mappedLines.size() != 1)
          return invalid("Ambiguous source mapping for checkpoint " + checkpoint.name, true);
        // A pseudo-instruction can expand to several addresses. Bind to its first.
        if (!checkpoint.pc || pc < *checkpoint.pc)
          checkpoint.pc = pc;
      }
    if (!checkpoint.pc)
      return invalid("Checkpoint has no following instruction: " + checkpoint.name, true);
    checkpoint.state = "unreached";
  }
  if (!ProcessorHandler::getProcessor()->supportsMemoryCheckpoints())
    return fail({{"status", "infrastructure_error"},
                 {"kind", "checkpoint_observation_unsupported"},
                 {"message", "This processor cannot provide ordered memory checkpoints"}});
  ProcessorHandler::setMemoryCheckpointObserver(
      [this](AInt pc) { captureCheckpoint(pc); });
  return 0;
}

void CLIRunner::captureCheckpoint(AInt pc) {
  for (auto &checkpoint : m_checkpoints) {
    if (!checkpoint.pc || *checkpoint.pc != pc || checkpoint.state == "captured")
      continue;
    if (++checkpoint.seen != checkpoint.visit)
      continue;
    for (const auto &[label, address, words] : checkpoint.dumps) {
      QVariantList values;
      for (unsigned i = 0; i < words; ++i)
        values.append(QString::number(ProcessorHandler::getMemory().readMemConst(address + i * 4, 4)));
      checkpoint.memory[label] = values;
    }
    checkpoint.state = "captured";
  }
}

QVariantMap CLIRunner::checkpointReport() const {
  QVariantMap report;
  for (const auto &checkpoint : m_checkpoints)
    report[checkpoint.name] = QVariantMap{
        {"state", checkpoint.state},
        {"visit", QVariant::fromValue(checkpoint.visit)},
        {"mem", checkpoint.memory}};
  return report;
}

int CLIRunner::validateInstructionRequirement() {
  QString problem = m_options.instructionRequirementError;
  if (problem.isEmpty() && m_options.instructionRequirementEnabled) {
    std::set<QString> available;
    for (const auto &instruction :
         ProcessorHandler::getAssembler()->getInstructionSet())
      if (instruction->size() == 4)
        available.insert(instruction->name());
    for (const auto &name : m_options.requiredInstructions)
      if (!available.count(name)) {
        problem =
            "'" + name +
            "' is not a canonical machine instruction in the "
            "selected ISA (use expanded names for compressed instructions)";
        break;
      }
    if (problem.isEmpty() && m_options.instructionSourceStart > 1) {
      if (m_options.srcType != SourceType::Assembly)
        problem = "--instruction-source-start requires assembly source";
      else {
        QFile source(m_options.src);
        // Let processInput report a missing/unreadable source file.
        if (source.open(QIODevice::ReadOnly)) {
          const auto lines = source.readAll().split('\n').size();
          if (m_options.instructionSourceStart > uint64_t(lines))
            problem = "--instruction-source-start is beyond the source file";
        }
      }
    }
  }
  if (problem.isEmpty())
    return 0;
  error(problem);
  return fail({{"status", "input_error"},
               {"kind", "invalid_instruction_requirement"},
               {"message", problem}});
}

QVariantMap CLIRunner::instructionRequirement() const {
  return evaluateInstructionRequirement(
      m_options.requiredInstructions, m_options.instructionSourceStart,
      ProcessorHandler::instructionHistogramSupported(),
      ProcessorHandler::instructionHistogram(),
      ProcessorHandler::getProgram()->sourceMapping,
      *ProcessorHandler::getAssembler());
}

/**
 * Applies --datainit memory writes ("<label>=<v1>,<v2>,...") by resolving
 * each label against the loaded program's symbol table and writing the
 * values as consecutive 4-byte words. This is what lets the grader inject
 * secret, per-attempt inputs instead of requiring students to hardcode them
 * in .data -- see docs/auto-grader-architecture.md Layer 1.
 *
 * @return 0 on success, or 1 if a label is unresolvable or a value is malformed.
 */
int CLIRunner::applyDataInit() {
  if (m_options.dataInit.isEmpty())
    return 0;

  info("Applying --datainit", false, true);

  QMap<QString, AInt> byName;
  if (auto program = ProcessorHandler::getProgram()) {
    for (const auto &[addr, sym] : program->symbols)
      byName[sym.v] = addr;
  }

  for (const auto &entry : m_options.dataInit) {
    const int eq = entry.indexOf('=');
    const QString label = entry.left(eq);
    const QString valuesStr = entry.mid(eq + 1);

    if (!byName.contains(label)) {
      error("Unknown symbol '" + label + "' specified (--datainit).");
      return fail({{"status", "input_error"},
                   {"kind", "unknown_symbol"},
                   {"symbol", label}});
    }
    const AInt addr = byName[label];

    const QStringList values = valuesStr.split(",");
    for (int i = 0; i < values.size(); ++i) {
      bool ok = false;
      const VInt v = decodeRadixValue(values[i], &ok);
      if (!ok) {
        error("Invalid value '" + values[i] + "' specified (--datainit).");
        return fail({{"status", "input_error"},
                     {"kind", "invalid_value"},
                     {"symbol", label},
                     {"value", values[i]}});
      }
      // Words are 4 bytes (RV32 word size), matching --memdump's stride.
      ProcessorHandler::writeMem(addr + i * 4, v, 4);
    }
  }

  return 0;
}

/**
 * Processes the input file based on the file source type in the provided CLI
 * options. The method prepares the program for the execution by assembling,
 * compiling, or loading the input file (based on the source type).
 *
 * @return 0 on success, or 1 if an error occurs during input file processing.
 */
int CLIRunner::processInput() {
  info("Processing input file", false, true);

  switch (m_options.srcType) {
  case SourceType::Assembly: {
    info("Assembling input file '" + m_options.src + "'");
    QFile inputFile(m_options.src);
    if (!inputFile.open(QIODevice::ReadOnly)) {
      error("Failed to open input file");
      return 1;
    }
    auto res = ProcessorHandler::getAssembler()->assembleRaw(
        inputFile.readAll(), &IOManager::get().assemblerSymbols());
    if (res.errors.empty())
      ProcessorHandler::loadProgram(std::make_shared<Program>(res.program));
    else {
      // Every assembler error carries the source line it came from; report
      // it 1-based, as editors number lines.
      error("Error during assembly:");
      QJsonArray errors;
      for (auto &err : res.errors) {
        QJsonObject e{{"message", err.errorMessage()}};
        if (err.isKnownSourceLine()) {
          e["line"] = static_cast<qint64>(err.sourceLine() + 1);
          info("line " + QString::number(err.sourceLine() + 1) + ": " +
                   err.errorMessage(),
               true);
        } else {
          e["line"] = QJsonValue::Null;
          info(err.errorMessage(), true);
        }
        errors.append(e);
      }
      return fail({{"status", "assembly_error"}, {"errors", errors}});
    }
    break;
  };
  case SourceType::FlatBinary: {
    info("Loading binary file '" + m_options.src + "'");
    Program p;
    QString err = loadFlatBinaryFile(p, m_options.src, 0, 0);
    if (!err.isEmpty()) {
      error(err);
      return 1;
    }
    ProcessorHandler::loadProgram(std::make_shared<Program>(p));
    break;
  }
  case SourceType::InternalELF:
  case SourceType::ExternalELF: {
    // Combining cases for InternalELF and ExternalELF because they share the
    // same actions
    info("Loading elf file '" + m_options.src + "'");
    Program p;
    QFile file(m_options.src);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
      error("Could not open file " + file.fileName());
      return 1;
    }
    auto info = LoadDialog::validateELFFile(
        file); // Checking the validity of the ELF file.
    if (!info.valid) {
      error(info.errorMessage);
      return 1;
    }
    if (!loadElfFile(p, file)) {
      error("Error while loading ELF file: '" + m_options.src + "'");
      return 1;
    }
    ProcessorHandler::loadProgram(std::make_shared<Program>(p));
    break;
  }
  case SourceType::C: {
    // For SourceType::C:
    // - Compile the C file, disabling graphical components.
    // - Treat the compiled file as an ExternalELF and process it.
    // - Display error output if compilation fails.
    info("Loading C file '" + m_options.src + "'");
    if (!CCManager::get().hasValidCC()) {
      error("No C compiler set.");
      return 1;
    }
    QFile file(m_options.src);
    if (!file.open(QIODevice::ReadOnly)) {
      error("Could not open file " + file.fileName());
      return 1;
    }
    QString fileContent = file.readAll();
    file.close();
    auto res = CCManager::get().compileRaw(fileContent, QString(),
                                           /* showProgressdiag = */ false);
    if (res.success) {
      m_options.src = res.outFile;
      m_options.srcType = SourceType::ExternalELF;
      processInput();
    } else if (!res.aborted) {
      error("Compilation failed. Error output was: " + CCManager::getError());
    }
    res.clean();
    break;
  }
  default:
    assert(false &&
           "Command-line support for this source type is not yet implemented");
  }

  return 0;
}

/**
 * Runs the processor model for the loaded program until the program is
 * finished (so ProcessorHandler::runFinished signal is emitted)
 *
 * @return 0 on success, or 1 if an error occurs during model execution.
 */
int CLIRunner::runModel() {
  info("Running model", false, true);

  QEventLoop loop;
  QObject::connect(ProcessorHandler::get(), &ProcessorHandler::runFinished,
                   &loop, &QEventLoop::quit);
  bool hadTimeout = false;
  QTimer timeoutTimer;
  timeoutTimer.setSingleShot(true);
  QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, &QEventLoop::quit);
  QObject::connect(&timeoutTimer, &QTimer::timeout, &loop,
                   [&]() { hadTimeout = true; });

  // Display status info every second when verbose output is enabled.
  QTimer infoTimer;
  QElapsedTimer elapsed;
  elapsed.start();
  infoTimer.connect(&infoTimer, &QTimer::timeout, this, [&]() {
    QTime timeFormat(0, 0);
    QString infostr =
        timeFormat.addMSecs(elapsed.elapsed()).toString("hh:mm:ss");
    const auto cycleCount = ProcessorHandler::getProcessor()->getCycleCount();
    const auto instrsRetired =
        ProcessorHandler::getProcessor()->getInstructionsRetired();
    infostr += "\tcycles: " + QString::number(cycleCount);
    infostr += "\tretired: " + QString::number(instrsRetired);
    info(infostr, false, false);
  });

  if (m_options.verbose)
    infoTimer.start(1000);

  // Start simulation
  ProcessorHandler::setMaxCycles(m_options.maxCycles);
  ProcessorHandler::setInstructionHistogramEnabled(
      m_options.instructionRequirementEnabled ||
      std::any_of(m_options.telemetry.begin(), m_options.telemetry.end(),
                  [](const auto &t) {
                    return t->key() == "instruction_histogram" &&
                           t->isEnabled();
                  }));
  ProcessorHandler::run();
  if (m_options.timeout != 0)
    timeoutTimer.start(m_options.timeout);
  loop.exec();

  // Event loop finished either by processor finishing or timeout. Determine the
  // cause and act.

  timeoutTimer.stop();
  infoTimer.stop();

  // Record the wall-clock execution time for the ExecutionTimeTelemetry.
  const qint64 elapsedMs = elapsed.elapsed();
  for (auto &telemetry : m_options.telemetry)
    if (auto *et = dynamic_cast<ExecutionTimeTelemetry *>(telemetry.get()))
      et->setElapsedMs(elapsedMs);

  if (hadTimeout) {
    ProcessorHandler::stopRun();
    error("Simulation did not finish within the specified timeout (" +
          QString::number(m_options.timeout) + " ms)");
    return fail({{"status", "timeout"}, {"timeout_ms", m_options.timeout}});
  }

  ProcessorHandler::setMemoryCheckpointObserver({});

  return 0;
}

/**
 * Handles post-execution tasks.
 * Open output file (if specified) or defaults to stdout and prints telemetry
 * data in either JSON or unstructured format.
 *
 * @return 0 on success, or 1 if an error occurs during post run tasks.
 */
int CLIRunner::postRun() {
  info("Post-run", false, true);

  // Open output stream
  std::unique_ptr<QTextStream> stream;
  std::unique_ptr<QFile> outputFile;
  if (m_options.outputFile.isEmpty()) {
    stream = std::make_unique<QTextStream>(stdout, QIODevice::WriteOnly);
  } else {
    outputFile = std::make_unique<QFile>(m_options.outputFile);
    if (!outputFile->open(QIODevice::Truncate | QIODevice::Text |
                          QIODevice::WriteOnly)) {
      error("Failed to open output file");
      return 1;
    }
    stream = std::make_unique<QTextStream>(outputFile.get());
  }

  if (m_options.jsonOutput) {
    // Telemetry output
    QJsonObject jsonOutput{{"status", ProcessorHandler::illegalInstruction()
                                        ? "runtime_error" : "ok"}};
    for (auto &telemetry : m_options.telemetry)
      if (telemetry->isEnabled())
        // Keyed on key() rather than prettyKey(): this output is machine-
        // consumed by the grading harness, and prettyKey() strings like
        // "# instructions retired" are not stable, parseable identifiers.
        jsonOutput.insert(
            telemetry->key(),
            QJsonValue::fromVariant(telemetry->report(/*json=*/true)));
    if (!m_options.checkpoints.empty())
      jsonOutput.insert("checkpoints", QJsonValue::fromVariant(checkpointReport()));
    if (m_options.instructionRequirementEnabled)
      jsonOutput.insert("instruction_requirement",
                        QJsonValue::fromVariant(instructionRequirement()));
    if (ProcessorHandler::illegalInstruction())
      jsonOutput.insert("exit", QJsonValue::fromVariant(ExitTelemetry().report(true)));
    *stream << QJsonDocument(jsonOutput).toJson(QJsonDocument::Indented);
  } else {
    if (const auto fault = ProcessorHandler::illegalInstruction()) {
      *stream << "Runtime error: illegal instruction encoding 0x"
              << QString::number(fault->encoding, 16) << " at address 0x"
              << QString::number(fault->pc, 16) << "\n";
    }
    // Telemetry output
    for (auto &telemetry : m_options.telemetry)
      if (telemetry->isEnabled()) {
        *stream << "===== " << telemetry->description() << "\n";
        QVariant reportedValue = telemetry->report(/*json=*/false);
        *stream << qVariantToString(reportedValue) << "\n";
      }
    if (m_options.instructionRequirementEnabled) {
      *stream << "===== instruction requirement\n";
      QVariant verdict = instructionRequirement();
      *stream << qVariantToString(verdict) << "\n";
    }
  }

  // Close output file if necessary
  if (!m_options.outputFile.isEmpty())
    outputFile->close();

  return ProcessorHandler::illegalInstruction() ? 1 : 0;
}

int CLIRunner::fail(QJsonObject result) {
  if (!m_options.jsonOutput)
    return 1;

  const QByteArray json = QJsonDocument(result).toJson(QJsonDocument::Indented);
  if (m_options.outputFile.isEmpty()) {
    std::cout << json.toStdString() << std::flush;
    return 1;
  }
  QFile outputFile(m_options.outputFile);
  if (!outputFile.open(QIODevice::Truncate | QIODevice::Text |
                       QIODevice::WriteOnly)) {
    error("Failed to open output file");
    return 1;
  }
  outputFile.write(json);
  return 1;
}

/**
 * Outputs an informational message to the standard output.
 * For formatting purposes the message can include a header or a specified
 * prefix.
 *
 * @param msg The QString message to print.
 * @param alwaysPrint If true, the message is printed regardless if the verbose
 * option is disabled.
 * @param header If true, the message is surrounded by a decorative header.
 * @param prefix The prefix for the message, added only if "header" is false.
 */
void CLIRunner::info(QString msg, bool alwaysPrint, bool header,
                     const QString &prefix) const {

  if (m_options.verbose || alwaysPrint) {
    if (header) {
      int headerWidth = 80;
      int headerLength = msg.length();
      int headerSpaces = (headerWidth - headerLength) / 2 - 2;
      msg.prepend(" ");
      msg.append(" ");
      for (int i = 0; i < headerSpaces; i++) {
        msg.prepend("=");
        msg.append("=");
      }
    } else
      msg.prepend(prefix + ": ");
    // Flush explicitly; CLI progress/error output must not sit in the buffer.
    std::cout << msg.toStdString() << '\n' << std::flush;
  }
}

/**
 * Prints an error message to stdout with an "ERROR" prefix.
 *
 * @param msg The error message to print.
 */
void CLIRunner::error(const QString &msg) { info(msg, true, false, "ERROR"); }

} // namespace Ripes
