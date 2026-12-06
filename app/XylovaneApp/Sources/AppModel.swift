// The app's state: one dataset, one strategy under construction, and the last
// run and sweep results. All mutation happens on the main actor; the engine
// work is synchronous and short enough for the UI to await it directly, except
// the sweep, which runs on the engine's own thread pool and is polled.

import Foundation
import Observation
import SwiftUI
import XylovaneKit

/// One editable condition in the builder. The UI edits these; the program is
/// generated from them, so the two cannot disagree about what is on screen.
struct ConditionRow: Identifiable, Equatable {
    enum Indicator: String, CaseIterable, Identifiable {
        case ema = "EMA"
        case sma = "SMA"
        case rsi = "RSI"
        case atr = "ATR"
        case bollingerUpper = "Bollinger upper"

        var id: String { rawValue }

        var `operator`: StrategyOperator {
            switch self {
            case .ema: return .ema
            case .sma: return .sma
            case .rsi: return .rsi
            case .atr: return .atr
            case .bollingerUpper: return .bollingerUpper
            }
        }
    }

    enum Comparator: String, CaseIterable, Identifiable {
        case crossesAbove = "crosses above"
        case crossesBelow = "crosses below"
        case greaterThan = "is above"
        case lessThan = "is below"

        var id: String { rawValue }

        var `operator`: StrategyOperator {
            switch self {
            case .crossesAbove: return .crossesAbove
            case .crossesBelow: return .crossesBelow
            case .greaterThan: return .greaterThan
            case .lessThan: return .lessThan
            }
        }

        var isCross: Bool { self == .crossesAbove || self == .crossesBelow }
    }

    enum RightSide: String, CaseIterable, Identifiable {
        case close = "close"
        case ema = "EMA"
        case sma = "SMA"
        case constant = "number"

        var id: String { rawValue }
    }

    var id = UUID()
    var rule: StrategyRule = .longEntry
    var indicator: Indicator = .ema
    var period: Int = 21
    var comparator: Comparator = .greaterThan
    var rightSide: RightSide = .ema
    var rightPeriod: Int = 55
    var constant: Double = 50
}

/// Builds one engine program from the condition rows.
///
/// Indicators are deduplicated by (operator, period) as they are added: two
/// rules that both use EMA 21 share one column, which is also how the engine's
/// own cache sees them.
struct ConditionSet: Equatable {
    var rows: [ConditionRow] = [
        ConditionRow(rule: .longEntry, indicator: .ema, period: 12,
                     comparator: .crossesAbove, rightSide: .ema, rightPeriod: 26),
        ConditionRow(rule: .longExit, indicator: .ema, period: 12,
                     comparator: .crossesBelow, rightSide: .ema, rightPeriod: 26),
    ]

    /// Build the program. Throws when a row would produce an invalid program,
    /// so the UI can show the reason instead of a silent no-op.
    func program() throws -> StrategyProgram {
        var program = StrategyProgram()

        func indicator(_ op: StrategyOperator, _ period: Int,
                       in program: inout StrategyProgram) throws -> Int32 {
            try program.add(op, period: Int32(period))
        }

        for row in rows {
            let left = try indicator(row.indicator.operator, row.period, in: &program)
            let right: Int32
            switch row.rightSide {
            case .close:
                right = try program.add(.close)
            case .ema:
                right = try indicator(.ema, row.rightPeriod, in: &program)
            case .sma:
                right = try indicator(.sma, row.rightPeriod, in: &program)
            case .constant:
                right = try program.add(.constant, constant: row.constant)
            }
            let condition = try program.add(row.comparator.operator, lhs: left, rhs: right)
            try program.setRule(row.rule, entry: condition)
        }
        return program
    }
}

@MainActor
@Observable
final class AppModel {
    // Dataset
    var dataset: XylovaneDataset?
    var datasetName: String = "no dataset"
    var rowCount: Int = 0
    var isGenerating = false
    var generationRows: Int = 500_000

    // Strategy
    var conditions = ConditionSet()
    var execution = ExecutionSettings()

    // Results
    var report: BacktestReport?
    var validation: ValidationReport?
    var curvePreview: [Double] = []
    var isRunning = false
    var lastRunMilliseconds: Double?

    // Sweep
    var sweepFast = ParameterAxis(first: 4, last: 40, step: 4)
    var sweepSlow = ParameterAxis(first: 20, last: 200, step: 10)
    var sweepProgress = SweepProgress(done: 0, total: 0, isRunning: false, wasCancelled: false)
    var sweepOutcome: SweepOutcome?
    var sweepTask: Task<Void, Never>?

    var errorMessage: String?

    // MARK: - Dataset

    func generateDataset() {
        guard !isGenerating else { return }
        isGenerating = true
        errorMessage = nil
        let rows = max(1_000, generationRows)
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("generated-\(rows).xylovane")
        do {
            var settings = BarsGenerationSettings()
            settings.threads = 0  // let the engine use every core
            let generated = try XylovaneDataset.generateBars(at: url, rows: rows,
                                                             settings: settings)
            adopt(generated, name: "synthetic · \(rows.formatted()) bars")
        } catch {
            errorMessage = String(describing: error)
        }
        isGenerating = false
    }

    func openDataset(at url: URL) {
        do {
            let opened = try XylovaneDataset(contentsOf: url)
            adopt(opened, name: url.lastPathComponent)
        } catch {
            errorMessage = String(describing: error)
        }
    }

    private func adopt(_ new: XylovaneDataset, name: String) {
        dataset?.close()
        dataset = new
        datasetName = name
        rowCount = new.rowCount
        report = nil
        validation = nil
        curvePreview = []
        sweepOutcome = nil
    }

    var closeColumn: UnsafeBufferPointer<Double> {
        dataset?.column(.close) ?? UnsafeBufferPointer(start: nil, count: 0)
    }

    // MARK: - Running

    /// Build and run the current conditions. Called on every debounced edit.
    func run() {
        guard let dataset, !isRunning else { return }
        isRunning = true
        errorMessage = nil
        do {
            let program = try conditions.program()
            let started = Date()
            let result = try dataset.run(program, settings: execution)
            lastRunMilliseconds = Date().timeIntervalSince(started) * 1_000
            report = result
            validation = try? dataset.validate(mcPaths: 512, trials: 1)
            // A preview copy for SwiftUI views that cannot hold a raw pointer
            // across a view update; the Metal chart uses the zero-copy buffer.
            let curve = dataset.lastCurve
            let stride = max(1, curve.count / 2_048)
            curvePreview = stride > 1
                ? Swift.stride(from: 0, to: curve.count, by: stride).map { curve.values[$0] }
                : Array(curve.values)
        } catch {
            errorMessage = String(describing: error)
        }
        isRunning = false
    }

    // MARK: - Sweeps

    func startSweep(useCache: Bool = false) {
        guard let dataset else { return }
        sweepTask?.cancel()
        sweepOutcome = nil
        var request = SweepRequest(fast: sweepFast, slow: sweepSlow)
        request.execution = execution
        request.usesSharedIndicatorCache = useCache
        request.threads = 0
        sweepTask = Task { [weak self] in
            guard let self else { return }
            do {
                let outcome = try await dataset.runSweep(request) { progress in
                    Task { @MainActor [weak self] in
                        self?.sweepProgress = progress
                    }
                }
                self.sweepOutcome = outcome
                self.sweepProgress = dataset.sweepProgress
            } catch {
                self.errorMessage = String(describing: error)
                self.sweepProgress = dataset.sweepProgress
            }
        }
    }

    func cancelSweep() {
        dataset?.cancelSweep()
    }

    /// Hide the keyboard-independent run button while a sweep owns the engine:
    /// the bridge keeps one set of results, so a run mid-sweep would race it.
    var engineBusy: Bool { sweepProgress.isRunning || isRunning }
}
