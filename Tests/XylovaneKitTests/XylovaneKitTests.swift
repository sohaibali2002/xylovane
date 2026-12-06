// Tests of the Swift surface against the real engine: a generated dataset,
// programs built by the same builder the UI uses, a run whose curve is read
// back through the zero-copy view, and a sweep with and without the shared
// indicator cache.
//
// `swift test` on Linux runs these against the engine compiled by SwiftPM, so
// they check the C++ boundary and the Swift wrapper together.

import XCTest
@testable import XylovaneKit

final class XylovaneKitTests: XCTestCase {
    private var directory: URL!

    override func setUpWithError() throws {
        directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("xylovane-kit-tests-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: directory)
    }

    private func dataset(rows: Int = 20_000) throws -> XylovaneDataset {
        var settings = BarsGenerationSettings()
        settings.threads = 2
        settings.seed = 11
        let url = directory.appendingPathComponent("bars-\(rows).xylovane")
        return try XylovaneDataset.generateBars(at: url, rows: rows, settings: settings)
    }

    func testEngineVersionIsReported() {
        XCTAssertTrue(xylovaneEngineVersion.contains("0.4.0"), xylovaneEngineVersion)
    }

    func testGeneratedDatasetOpensWithValidChecksums() throws {
        let bars = try dataset(rows: 5_000)
        XCTAssertEqual(bars.rowCount, 5_000)
        XCTAssertGreaterThan(bars.columnCount, 0)
        XCTAssertGreaterThan(bars.mappedBytes, 5_000 * 8)
        XCTAssertTrue(bars.checksumsValid)
        let close = bars.column(.close)
        XCTAssertEqual(close.count, 5_000)
        XCTAssertTrue(close.allSatisfy { $0.isFinite && $0 > 0 })
        // A view of the same column twice points at the same mapping.
        XCTAssertEqual(bars.column(.close).baseAddress, close.baseAddress)
    }

    func testDatasetReopensFromDisk() throws {
        var settings = BarsGenerationSettings()
        settings.seed = 3
        let url = directory.appendingPathComponent("reopen.xylovane")
        let generated = try XylovaneDataset.generateBars(at: url, rows: 4_000, settings: settings)
        let rows = generated.rowCount
        generated.close()

        let reopened = try XylovaneDataset(contentsOf: url)
        XCTAssertEqual(reopened.rowCount, rows)
        XCTAssertTrue(reopened.checksumsValid)
    }

    func testEmaCrossProgramIsValidAndTrades() throws {
        let bars = try dataset()
        let program = try StrategyProgram.emaCross(fast: 8, slow: 30)
        XCTAssertTrue(program.isValid)
        XCTAssertEqual(program.indicatorCount, 2)
        XCTAssertEqual(StrategyProgram.maxNodes, 64)
        XCTAssertEqual(StrategyProgram.noNode, -1)

        let report = try bars.run(program)
        XCTAssertEqual(report.status, .ok)
        XCTAssertTrue(report.isValid)
        XCTAssertGreaterThan(report.fills, 0)
        XCTAssertGreaterThan(report.finalEquity, 0)
        XCTAssertEqual(report.invariantViolations, 0)

        let curve = bars.lastCurve
        XCTAssertGreaterThan(curve.count, 0)
        XCTAssertEqual(curve.values.count, curve.timestamps.count)
        XCTAssertEqual(curve.count, report.events)
        // Timestamps are the file's own and must increase.
        for index in 1..<curve.count {
            XCTAssertGreaterThanOrEqual(curve.timestamps[index], curve.timestamps[index - 1])
        }
    }

    func testRunIsDeterministic() throws {
        let bars = try dataset(rows: 12_000)
        let program = try StrategyProgram.rsiReversion(period: 14, oversold: 35, overbought: 65)
        let first = try bars.run(program)
        let firstCurve = Array(bars.lastCurve.values)
        let second = try bars.run(program)
        let secondCurve = Array(bars.lastCurve.values)
        XCTAssertEqual(first.fills, second.fills)
        XCTAssertEqual(first.finalEquity, second.finalEquity)
        XCTAssertEqual(firstCurve, secondCurve)
    }

    func testBuiltProgramsPassTheEnginesValidation() throws {
        let programs = [
            try StrategyProgram.emaCross(fast: 5, slow: 21),
            try StrategyProgram.rsiReversion(),
            try StrategyProgram.bollingerBreakout(),
            try StrategyProgram.trendPullback(),
        ]
        for program in programs {
            XCTAssertTrue(program.isValid, "program rejected: \(program.nodes)")
        }
    }

    func testBuilderRails() throws {
        XCTAssertThrowsError(try StrategyProgram.emaCross(fast: 20, slow: 10)) { error in
            XCTAssertTrue(error is XylovaneError)
        }
        var program = StrategyProgram()
        XCTAssertThrowsError(try program.setRule(.longEntry, entry: 0)) { error in
            XCTAssertTrue(error is XylovaneError)
        }
        let ema = try program.add(.ema, period: 10)
        // An indicator is not a condition, so it cannot be a rule on its own.
        XCTAssertThrowsError(try program.setRule(.longEntry, entry: ema))
        // Operands must point backwards.
        XCTAssertThrowsError(try program.add(.greaterThan, lhs: 5, rhs: 0))
        // Indicator periods are checked, not clamped.
        XCTAssertThrowsError(try program.add(.ema, period: 0))
        // At most twelve indicator columns.
        var wide = StrategyProgram()
        for period in 1...StrategyProgram.maxIndicators {
            _ = try wide.add(.ema, period: Int32(period))
        }
        XCTAssertThrowsError(try wide.add(.ema, period: 99))
    }

    func testValidationOfARun() throws {
        let bars = try dataset(rows: 15_000)
        let program = try StrategyProgram.emaCross(fast: 7, slow: 25)
        _ = try bars.run(program)
        let validation = try bars.validate(mcPaths: 128, trials: 1)
        XCTAssertTrue(validation.isValid)
        XCTAssertEqual(validation.trials, 1)
        XCTAssertEqual(validation.bootstrapPaths, 128)
        XCTAssertLessThanOrEqual(validation.drawdownP50, validation.drawdownP99)
    }

    func testSweepWithAndWithoutSharedCache() async throws {
        let bars = try dataset(rows: 10_000)
        var request = SweepRequest(fast: ParameterAxis(first: 4, last: 12, step: 4),
                                   slow: ParameterAxis(first: 16, last: 32, step: 8))
        request.threads = 2
        XCTAssertEqual(request.combinationCount, 9)

        let plain = try await bars.runSweep(request)
        XCTAssertEqual(plain.points.count, 9)
        XCTAssertFalse(plain.usedCache)
        XCTAssertNotNil(plain.best)

        // Progress must end at the total, not somewhere short of it.
        let progress = bars.sweepProgress
        XCTAssertFalse(progress.isRunning)
        XCTAssertEqual(progress.fraction, 1, accuracy: 0.001)

        request.usesSharedIndicatorCache = true
        let cached = try await bars.runSweep(request)
        XCTAssertTrue(cached.usedCache)
        XCTAssertEqual(cached.cachedSeries, 6)  // 4, 8, 12 and 16, 24, 32
        XCTAssertGreaterThan(cached.cachedBytes, 0)
        XCTAssertEqual(cached.points.count, plain.points.count)
        for (left, right) in zip(cached.points, plain.points) {
            XCTAssertEqual(left.fast, right.fast)
            XCTAssertEqual(left.slow, right.slow)
            XCTAssertEqual(left.sharpe, right.sharpe)
            XCTAssertEqual(left.totalReturn, right.totalReturn)
            XCTAssertEqual(left.maxDrawdown, right.maxDrawdown)
            XCTAssertEqual(left.fills, right.fills)
        }
        XCTAssertEqual(cached.bestIndex, plain.bestIndex)
        XCTAssertGreaterThan(bars.lastSweepBestCurve.count, 0)
    }

    func testSweepRejectsAnEmptyAxis() throws {
        let bars = try dataset(rows: 3_000)
        var request = SweepRequest(fast: ParameterAxis(first: 10, last: 4, step: 2),
                                   slow: ParameterAxis(first: 20, last: 40, step: 5))
        XCTAssertThrowsError(try bars.startSweep(request))
        request.fast = ParameterAxis(first: 4, last: 8, step: 2)
        request.slow = ParameterAxis(first: 2, last: 6, step: 2)
        XCTAssertThrowsError(try bars.startSweep(request),
                             "slow periods must exceed the fast periods")
    }

    func testProgressStreamYieldsTheFinalTick() async throws {
        let bars = try dataset(rows: 8_000)
        var request = SweepRequest(fast: ParameterAxis(first: 4, last: 10, step: 3),
                                   slow: ParameterAxis(first: 18, last: 30, step: 6))
        request.threads = 2
        try bars.startSweep(request)

        var ticks: [SweepProgress] = []
        for await tick in bars.sweepProgressStream(interval: .milliseconds(10)) {
            ticks.append(tick)
        }
        XCTAssertFalse(ticks.isEmpty)
        XCTAssertEqual(ticks.last?.isRunning, false)
        let outcome = try bars.sweepOutcome(for: request)
        XCTAssertEqual(outcome.points.count, request.combinationCount)
    }
}
