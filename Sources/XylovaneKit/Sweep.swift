// Grid sweeps: a two-axis EMA search that runs on the engine's thread pool,
// with progress read from the bridge's atomic counters and results exposed as
// plain values for the dashboard.
//
// Progress is polled, not pushed, because that is what the bridge offers: a
// monotonically increasing counter and a total. Polling costs one load per tick
// and keeps the Swift side free of locks over memory the C++ threads are
// writing.

import CXylovaneBridge
import Foundation

/// One axis of the grid: `first`, `first + step`, ... up to `last`.
public struct ParameterAxis: Sendable {
    public var first: Int32
    public var last: Int32
    public var step: Int32

    public init(first: Int32, last: Int32, step: Int32 = 2) {
        self.first = first
        self.last = last
        self.step = step
    }

    /// Values this axis will sweep, in order.
    public var values: [Int32] {
        guard step > 0, last >= first else { return [] }
        var out: [Int32] = []
        var value = first
        while value <= last {
            out.append(value)
            value += step
        }
        return out
    }

    public var isEmpty: Bool { values.isEmpty }
}

public struct SweepRequest: Sendable {
    public var fast: ParameterAxis
    public var slow: ParameterAxis
    public var threads: Int = 0
    public var longOnly: Bool = false
    public var maxCombinations: Int = 0
    public var execution: ExecutionSettings = .init()
    /// Build one shared cache of indicator columns before running the grid.
    /// Off by default: measured on Linux x86_64 it was 2-3% slower than
    /// recomputing per combination (see SweepSpec::cache_indicators), so the
    /// switch exists for measurement rather than for speed.
    public var usesSharedIndicatorCache: Bool = false

    public init(fast: ParameterAxis, slow: ParameterAxis) {
        self.fast = fast
        self.slow = slow
    }

    public var combinationCount: Int {
        let count = fast.values.count * slow.values.count
        if maxCombinations > 0 { return min(count, maxCombinations) }
        return count
    }
}

/// One cell of the grid.
public struct SweepPoint: Sendable, Identifiable {
    public let fast: Int32
    public let slow: Int32
    public let status: RunStatus
    public let skipped: Bool
    public let cancelled: Bool
    public let fills: Int
    public let sharpe: Double
    public let totalReturn: Double
    public let maxDrawdown: Double
    public let stability: Double
    public let deflatedSharpe: Double

    public var id: Int32 { fast &* 1_000 &+ slow }

    init(_ entry: xylovane_bridge.SweepEntry) {
        fast = entry.fast
        slow = entry.slow
        status = RunStatus(raw: entry.status)
        skipped = entry.skipped != 0
        cancelled = entry.cancelled != 0
        fills = Int(entry.fills)
        sharpe = entry.sharpe
        totalReturn = entry.total_return
        maxDrawdown = entry.max_drawdown
        stability = entry.stability
        deflatedSharpe = entry.deflated_sharpe
    }
}

public struct SweepProgress: Sendable, Equatable {
    public let done: Int
    public let total: Int
    public let isRunning: Bool
    public let wasCancelled: Bool

    public var fraction: Double {
        guard total > 0 else { return 0 }
        return min(1, Double(done) / Double(total))
    }
}

/// Everything a finished sweep produced.
public struct SweepOutcome: Sendable {
    public let points: [SweepPoint]
    public let bestIndex: Int
    public let usedCache: Bool
    public let cachedSeries: Int
    public let cachedBytes: Int
    public let fastValues: [Int32]
    public let slowValues: [Int32]

    public var best: SweepPoint? {
        guard bestIndex >= 0 && bestIndex < points.count else { return nil }
        return points[bestIndex]
    }

    /// Value of `points[point].sharpe` normalised to 0...1 across the grid, for
    /// the heatmap. Non-finite Sharpes map to 0 rather than to a colour.
    public func normalisedSharpe(at point: SweepPoint) -> Double {
        let finite = points.map(\.sharpe).filter(\.isFinite)
        guard let low = finite.min(), let high = finite.max(), high > low else {
            return 0
        }
        guard point.sharpe.isFinite else { return 0 }
        return (point.sharpe - low) / (high - low)
    }
}

extension XylovaneDataset {
    /// Start a sweep. Returns immediately; the work runs on the engine pool.
    public func startSweep(_ request: SweepRequest) throws {
        try requireOpen()
        guard !request.fast.isEmpty, !request.slow.isEmpty else {
            throw XylovaneError.invalidArgument("both axes need at least one period")
        }
        if request.slow.values.first.map({ $0 <= (request.fast.values.first ?? 0) }) ?? false {
            throw XylovaneError.invalidArgument("slow periods must exceed the fast periods")
        }

        var config = xylovane_bridge.SweepConfig()
        config.fast_first = request.fast.first
        config.fast_last = request.fast.last
        config.fast_step = request.fast.step
        config.slow_first = request.slow.first
        config.slow_last = request.slow.last
        config.slow_step = request.slow.step
        config.threads = Int32(clamping: request.threads)
        config.long_only = request.longOnly ? 1 : 0
        config.max_combinations = Int32(clamping: request.maxCombinations)
        config.allocation = request.execution.allocation
        config.initial_cash = request.execution.initialCash
        config.slippage_bps = request.execution.slippageBps
        config.taker_fee_bps = request.execution.takerFeeBps
        config.maker_fee_bps = request.execution.makerFeeBps
        config.latency_feed_ns = request.execution.latencyFeedNanoseconds
        config.latency_order_ns = request.execution.latencyOrderNanoseconds
        config.seed = request.execution.seed
        config.indicator_cache = request.usesSharedIndicatorCache ? 1 : 0

        var handle = rawHandle
        try XylovaneError.check(xylovane_bridge.sweep_start(&handle, &config))
    }

    /// Cancel a running sweep. It finishes the combination in flight, so this
    /// is a request, not an abort; the outcome reports what was completed.
    public func cancelSweep() {
        xylovane_bridge.sweep_cancel()
    }

    public var sweepProgress: SweepProgress {
        let state = xylovane_bridge.sweep_state()
        return SweepProgress(done: Int(xylovane_bridge.sweep_done()),
                             total: Int(xylovane_bridge.sweep_total()),
                             isRunning: state == 1,
                             wasCancelled: state == 4)
    }

    /// Poll the engine's counters and yield progress until the sweep ends.
    public func sweepProgressStream(interval: Duration = .milliseconds(50))
        -> AsyncStream<SweepProgress> {
        AsyncStream { continuation in
            let task = Task {
                var last = SweepProgress(done: -1, total: 0, isRunning: true,
                                         wasCancelled: false)
                while !Task.isCancelled {
                    let progress = sweepProgress
                    if progress != last {
                        continuation.yield(progress)
                        last = progress
                    }
                    if !progress.isRunning { break }
                    try? await Task.sleep(for: interval)
                }
                continuation.finish()
            }
            continuation.onTermination = { _ in task.cancel() }
        }
    }

    /// Run a sweep to completion, reporting progress through `onProgress`.
    /// Throws when the engine reports a failure; a cancelled sweep returns what
    /// finished instead of throwing.
    public func runSweep(_ request: SweepRequest,
                         onProgress: (@Sendable (SweepProgress) -> Void)? = nil) async throws
        -> SweepOutcome {
        try startSweep(request)
        while sweepProgress.isRunning {
            onProgress?(sweepProgress)
            try await Task.sleep(for: .milliseconds(33))
        }
        onProgress?(sweepProgress)
        let state = xylovane_bridge.sweep_state()
        if state == 3 {
            let message = String(cString: xylovane_bridge.sweep_error())
            throw XylovaneError.engine(status: 3,
                                       message: message.isEmpty ? "sweep failed" : message)
        }
        return try sweepOutcome(for: request)
    }

    /// Read the results of the last sweep.
    public func sweepOutcome(for request: SweepRequest) throws -> SweepOutcome {
        let count = Int(xylovane_bridge.sweep_result_count())
        guard count > 0 else {
            throw XylovaneError.invalidArgument("the sweep produced no results")
        }
        var points: [SweepPoint] = []
        points.reserveCapacity(count)
        for index in 0..<count {
            var entry = xylovane_bridge.SweepEntry()
            guard xylovane_bridge.sweep_entry_at(Int64(index), &entry) else { continue }
            points.append(SweepPoint(entry))
        }
        return SweepOutcome(
            points: points,
            bestIndex: Int(xylovane_bridge.sweep_best_index()),
            usedCache: xylovane_bridge.sweep_used_indicator_cache() != 0,
            cachedSeries: Int(xylovane_bridge.sweep_cached_series()),
            cachedBytes: Int(xylovane_bridge.sweep_cached_bytes()),
            fastValues: request.fast.values,
            slowValues: request.slow.values)
    }

    /// Equity curve of the best combination of the last sweep. Valid until the
    /// next sweep or run.
    public var lastSweepBestCurve: EquityCurve {
        var count: Int64 = 0
        let values = xylovane_bridge.sweep_best_equity_curve(&count)
        guard let values, count > 0 else {
            return EquityCurve(values: UnsafeBufferPointer(start: nil, count: 0),
                               timestamps: UnsafeBufferPointer(start: nil, count: 0))
        }
        return EquityCurve(values: UnsafeBufferPointer(start: values, count: Int(count)),
                           timestamps: UnsafeBufferPointer(start: nil, count: 0))
    }
}
