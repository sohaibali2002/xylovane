// Running a program, reading its equity curve without copying it, and the
// statistical checks that decide whether the result means anything.

import CXylovaneBridge

/// Costs and sizing shared by single runs and sweeps.
public struct ExecutionSettings: Sendable {
    public var allocation: Double = 0.95
    public var initialCash: Double = 100_000
    public var slippageBps: Double = 1
    public var takerFeeBps: Double = 0.5
    public var makerFeeBps: Double = 0.2
    public var allowShort: Bool = true
    public var latencyFeedNanoseconds: Int64 = 0
    public var latencyOrderNanoseconds: Int64 = 0
    public var seed: UInt64 = 42

    public init() {}
}

/// What one run produced, flattened for the UI.
public struct BacktestReport: Sendable {
    public let status: RunStatus
    public let isValid: Bool
    public let isAnnualised: Bool
    public let invariantViolations: Int
    public let initialEquity: Double
    public let finalEquity: Double
    public let totalReturn: Double
    public let cagr: Double
    public let annualisedVolatility: Double
    public let sharpe: Double
    public let sortino: Double
    public let calmar: Double
    public let maxDrawdown: Double
    public let winRate: Double
    public let profitFactor: Double
    public let feesPaid: Double
    public let fills: Int
    public let closingFills: Int
    public let ordersSubmitted: Int
    public let events: Int
    public let medianLatencyNanoseconds: Double
    public let p99LatencyNanoseconds: Double
    public let wallSeconds: Double

    init(_ s: xylovane_bridge.BacktestSummary) {
        status = RunStatus(raw: s.status)
        isValid = s.valid != 0
        isAnnualised = s.annualised != 0
        invariantViolations = Int(s.invariant_violations)
        initialEquity = s.initial_equity
        finalEquity = s.final_equity
        totalReturn = s.total_return
        cagr = s.cagr
        annualisedVolatility = s.annualized_volatility
        sharpe = s.sharpe
        sortino = s.sortino
        calmar = s.calmar
        maxDrawdown = s.max_drawdown
        winRate = s.win_rate
        profitFactor = s.profit_factor
        feesPaid = s.fees_paid
        fills = Int(s.fills)
        closingFills = Int(s.closing_fills)
        ordersSubmitted = Int(s.orders_submitted)
        events = Int(s.events)
        medianLatencyNanoseconds = s.p50_latency_ns
        p99LatencyNanoseconds = s.p99_latency_ns
        wallSeconds = s.wall_seconds
    }
}

/// A zero-copy view of the most recent run's equity curve and timestamps.
///
/// The memory belongs to the bridge and stays valid until the next run, the
/// next sweep, or the dataset closing - whichever comes first. The Metal
/// renderer uploads straight from these pointers, which is the whole point of
/// returning them instead of an Array.
// Unchecked on purpose: the buffers are plain, read-only memory owned by the
// bridge's run storage, not shared mutable state. Sending the view to another
// thread is safe for reading; the lifetime rule above is the caller's to keep.
public struct EquityCurve: @unchecked Sendable {
    public let values: UnsafeBufferPointer<Double>
    public let timestamps: UnsafeBufferPointer<Int64>

    public var count: Int { values.count }
    public var isEmpty: Bool { values.isEmpty }
    public var last: Double? { values.last }
}

/// Deflated Sharpe, bootstrap drawdown and terminal-return percentiles.
public struct ValidationReport: Sendable {
    public let isValid: Bool
    public let trials: Int
    public let bootstrapPaths: Int
    public let sharpePerSample: Double
    public let sharpeAnnualised: Double
    public let deflatedSharpe: Double
    public let expectedMaxSharpe: Double
    public let drawdownP50: Double
    public let drawdownP95: Double
    public let drawdownP99: Double
    public let terminalP05: Double
    public let terminalP50: Double
    public let terminalP95: Double

    init(_ s: xylovane_bridge.ValidationSummary) {
        isValid = s.valid != 0
        trials = Int(s.trials)
        bootstrapPaths = Int(s.paths)
        sharpePerSample = s.sharpe_per_sample
        sharpeAnnualised = s.sharpe_annualized
        deflatedSharpe = s.deflated_sharpe
        expectedMaxSharpe = s.expected_max_sharpe
        drawdownP50 = s.drawdown_p50
        drawdownP95 = s.drawdown_p95
        drawdownP99 = s.drawdown_p99
        terminalP05 = s.terminal_p05
        terminalP50 = s.terminal_p50
        terminalP95 = s.terminal_p95
    }
}

extension XylovaneDataset {
    /// Run a program. Blocking and serialised: the bridge holds one curve.
    public func run(_ program: StrategyProgram,
                    settings: ExecutionSettings = .init()) throws -> BacktestReport {
        try requireOpen()
        var view = program.bridgeView
        guard xylovane_bridge.ast_program_valid(&view) else {
            throw XylovaneError.invalidProgram("the engine rejected this program")
        }
        var config = xylovane_bridge.AstRunConfig()
        config.allocation = settings.allocation
        config.initial_cash = settings.initialCash
        config.slippage_bps = settings.slippageBps
        config.taker_fee_bps = settings.takerFeeBps
        config.maker_fee_bps = settings.makerFeeBps
        config.allow_short = settings.allowShort ? 1 : 0
        config.latency_feed_ns = settings.latencyFeedNanoseconds
        config.latency_order_ns = settings.latencyOrderNanoseconds
        config.seed = settings.seed

        var summary = xylovane_bridge.BacktestSummary()
        var handle = rawHandle
        try XylovaneError.check(
            xylovane_bridge.ast_run(&handle, &config, &view, &summary))
        return BacktestReport(summary)
    }

    /// The curve of the most recent run. Empty when no run has happened.
    public var lastCurve: EquityCurve {
        var count: Int64 = 0
        let values = xylovane_bridge.backtest_equity_curve(&count)
        var timestampCount: Int64 = 0
        let stamps = xylovane_bridge.backtest_equity_timestamps(&timestampCount)
        guard let values, let stamps, count > 0, timestampCount == count else {
            return EquityCurve(values: UnsafeBufferPointer(start: nil, count: 0),
                               timestamps: UnsafeBufferPointer(start: nil, count: 0))
        }
        return EquityCurve(
            values: UnsafeBufferPointer(start: values, count: Int(count)),
            timestamps: UnsafeBufferPointer(start: stamps, count: Int(count)))
    }

    /// Validate the most recent run. `trials` is the number of strategies that
    /// were searched to find it: pass 1 for a single strategy, the grid size
    /// for the winner of a sweep.
    public func validate(mcPaths: Int = 512, blockSize: Int = 0,
                         trials: Int = 1) throws -> ValidationReport {
        try requireOpen()
        var summary = xylovane_bridge.ValidationSummary()
        try XylovaneError.check(xylovane_bridge.backtest_validate(
            Int32(clamping: mcPaths), Int32(clamping: blockSize),
            Int32(clamping: trials), &summary))
        return ValidationReport(summary)
    }
}
