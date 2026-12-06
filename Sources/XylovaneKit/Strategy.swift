// Strategy programs as the app builds them: a fixed, flat list of nodes plus
// four rule entry points, mirroring the engine's AstProgram one to one.
//
// There is no expression tree in Swift on purpose. A tree would have to be
// flattened on every run and could disagree with the engine's evaluator about
// evaluation order; building the flat program directly means the UI edits
// exactly the bytes the engine executes.

import CXylovaneBridge

/// Operators the rule builder can place. The raw values are the bridge's own
/// numbering, which the C++ side static_asserts against the engine enum.
public enum StrategyOperator: Int32, Sendable, CaseIterable {
    case constant = 0
    case open = 1
    case high = 2
    case low = 3
    case close = 4
    case volume = 5
    case ema = 6
    case sma = 7
    case standardDeviation = 8
    case rsi = 9
    case atr = 10
    case bollingerMiddle = 11
    case bollingerUpper = 12
    case bollingerLower = 13
    case add = 14
    case subtract = 15
    case multiply = 16
    case divide = 17
    case greaterThan = 18
    case lessThan = 19
    case greaterOrEqual = 20
    case lessOrEqual = 21
    case equal = 22
    case crossesAbove = 23
    case crossesBelow = 24
    case and = 25
    case or = 26
    case not = 27

    /// Whether the operator produces a value from the price column (an
    /// indicator) rather than from other nodes.
    public var isIndicator: Bool {
        switch self {
        case .ema, .sma, .standardDeviation, .rsi, .atr,
             .bollingerMiddle, .bollingerUpper, .bollingerLower:
            return true
        default:
            return false
        }
    }

    /// Whether the operator reads only price columns.
    public var isPriceSeries: Bool {
        switch self {
        case .open, .high, .low, .close, .volume: return true
        default: return false
        }
    }

    /// How the node is drawn in the builder.
    public var title: String {
        switch self {
        case .constant: return "Number"
        case .open: return "Open"
        case .high: return "High"
        case .low: return "Low"
        case .close: return "Close"
        case .volume: return "Volume"
        case .ema: return "EMA"
        case .sma: return "SMA"
        case .standardDeviation: return "Std dev"
        case .rsi: return "RSI"
        case .atr: return "ATR"
        case .bollingerMiddle: return "Bollinger mid"
        case .bollingerUpper: return "Bollinger upper"
        case .bollingerLower: return "Bollinger lower"
        case .add: return "Add"
        case .subtract: return "Subtract"
        case .multiply: return "Multiply"
        case .divide: return "Divide"
        case .greaterThan: return "Greater than"
        case .lessThan: return "Less than"
        case .greaterOrEqual: return "At least"
        case .lessOrEqual: return "At most"
        case .equal: return "Equals"
        case .crossesAbove: return "Crosses above"
        case .crossesBelow: return "Crosses below"
        case .and: return "And"
        case .or: return "Or"
        case .not: return "Not"
        }
    }

    /// Operators that can sit in a rule slot: a rule is a condition.
    public var isCondition: Bool {
        switch self {
        case .greaterThan, .lessThan, .greaterOrEqual, .lessOrEqual, .equal,
             .crossesAbove, .crossesBelow, .and, .or, .not:
            return true
        default:
            return false
        }
    }
}

/// The four rule slots the engine evaluates, in order.
public enum StrategyRule: Int, Sendable, CaseIterable {
    case longEntry = 0
    case longExit = 1
    case shortEntry = 2
    case shortExit = 3

    public var title: String {
        switch self {
        case .longEntry: return "Go long when"
        case .longExit: return "Close long when"
        case .shortEntry: return "Go short when"
        case .shortExit: return "Close short when"
        }
    }
}

/// A complete strategy. Value type: editing the builder makes a copy, and a run
/// receives a snapshot that cannot change underneath it.
public struct StrategyProgram: Sendable, Equatable {
    public struct Node: Sendable, Equatable {
        public var op: StrategyOperator
        public var lhs: Int32
        public var rhs: Int32
        public var period: Int32
        public var constant: Double

        public init(op: StrategyOperator, lhs: Int32 = -1, rhs: Int32 = -1,
                    period: Int32 = 0, constant: Double = 0) {
            self.op = op
            self.lhs = lhs
            self.rhs = rhs
            self.period = period
            self.constant = constant
        }
    }

    public private(set) var nodes: [Node] = []
    /// Rule entry per StrategyRule, -1 when the rule is unused.
    public private(set) var rules: [Int32] = [-1, -1, -1, -1]

    public static let maxNodes = Int(xylovane_bridge.ast_node_limit())
    public static let noNode: Int32 = xylovane_bridge.ast_no_node()
    /// The engine binds at most twelve indicator columns per program; the
    /// builder enforces the same rail instead of failing at run time.
    public static var maxIndicators: Int { Int(xylovane_bridge.ast_series_limit()) }

    public init() {}

    /// Indicator nodes currently in the program.
    public var indicatorCount: Int {
        nodes.reduce(0) { $0 + ($1.op.isIndicator ? 1 : 0) }
    }

    public var isFull: Bool { nodes.count >= StrategyProgram.maxNodes }

    /// Append a node. Throws rather than silently truncating at the engine's
    /// limits: a strategy that lost a condition is a wrong strategy.
    @discardableResult
    public mutating func add(_ op: StrategyOperator,
                             lhs: Int32 = StrategyProgram.noNode,
                             rhs: Int32 = StrategyProgram.noNode, period: Int32 = 0,
                             constant: Double = 0) throws -> Int32 {
        if isFull {
            throw XylovaneError.invalidProgram("a program holds at most \(StrategyProgram.maxNodes) nodes")
        }
        if op.isIndicator {
            if period < 1 || period > 4096 {
                throw XylovaneError.invalidProgram("an indicator period must be 1...4096")
            }
            if indicatorCount >= StrategyProgram.maxIndicators {
                throw XylovaneError.invalidProgram(
                    "a program holds at most \(StrategyProgram.maxIndicators) indicator columns")
            }
        }
        let index = Int32(nodes.count)
        for operand in [lhs, rhs] where operand != StrategyProgram.noNode {
            if operand < 0 || operand >= index {
                throw XylovaneError.invalidProgram("an operand must reference an earlier node")
            }
        }
        nodes.append(Node(op: op, lhs: lhs, rhs: rhs, period: period, constant: constant))
        return index
    }

    /// Point a rule at a node. The node must be a condition.
    public mutating func setRule(_ rule: StrategyRule, entry: Int32) throws {
        guard entry >= 0 && entry < Int32(nodes.count) else {
            throw XylovaneError.invalidProgram("a rule must reference an existing node")
        }
        guard nodes[Int(entry)].op.isCondition else {
            throw XylovaneError.invalidProgram("\(nodes[Int(entry)].op.title) is not a condition")
        }
        rules[rule.rawValue] = entry
    }

    public mutating func clearRule(_ rule: StrategyRule) {
        rules[rule.rawValue] = -1
    }

    /// The program the bridge validates and runs.
    public var bridgeView: xylovane_bridge.AstProgramView {
        var view = xylovane_bridge.AstProgramView()
        view.node_count = Int32(nodes.count)

        // C fixed-size arrays import into Swift as tuples, which cannot be
        // subscripted. A tuple of homogeneous elements has the same layout as
        // the C array, so the elements are written through a rebound pointer.
        // tests/XylovaneKitTests run a built program through the engine, which
        // is what proves this layout assumption rather than asserting it here.
        withUnsafeMutablePointer(to: &view.rules) { pointer in
            pointer.withMemoryRebound(to: Int32.self, capacity: rules.count) { raw in
                for (slot, entry) in rules.enumerated() { raw[slot] = entry }
            }
        }
        withUnsafeMutablePointer(to: &view.nodes) { pointer in
            pointer.withMemoryRebound(to: xylovane_bridge.AstNodeView.self,
                                      capacity: nodes.count) { raw in
                for (index, node) in nodes.enumerated() {
                    var converted = xylovane_bridge.AstNodeView()
                    converted.op = node.op.rawValue
                    converted.lhs = node.lhs
                    converted.rhs = node.rhs
                    converted.period = node.period
                    converted.constant = node.constant
                    raw[index] = converted
                }
            }
        }
        return view
    }

    public var isValid: Bool {
        var view = bridgeView
        return xylovane_bridge.ast_program_valid(&view)
    }

    // MARK: - Ready-made programs

    /// EMA fast crossing above EMA slow enters long, the opposite cross exits
    /// and enters short. The same shape the engine's sweep evaluates.
    public static func emaCross(fast: Int32, slow: Int32) throws -> StrategyProgram {
        if fast < 1 || slow <= fast {
            throw XylovaneError.invalidArgument("slow period must exceed the fast period")
        }
        var program = StrategyProgram()
        let fastNode = try program.add(.ema, period: fast)
        let slowNode = try program.add(.ema, period: slow)
        let up = try program.add(.crossesAbove, lhs: fastNode, rhs: slowNode)
        let down = try program.add(.crossesBelow, lhs: fastNode, rhs: slowNode)
        try program.setRule(.longEntry, entry: up)
        try program.setRule(.longExit, entry: down)
        try program.setRule(.shortEntry, entry: down)
        try program.setRule(.shortExit, entry: up)
        return program
    }

    /// Classic mean reversion: buy when RSI is below `oversold`, sell when it is
    /// above `overbought`.
    public static func rsiReversion(period: Int32 = 14, oversold: Double = 30,
                                    overbought: Double = 70) throws -> StrategyProgram {
        if !(oversold < overbought) {
            throw XylovaneError.invalidArgument("oversold must sit below overbought")
        }
        var program = StrategyProgram()
        let rsi = try program.add(.rsi, period: period)
        let low = try program.add(.constant, constant: oversold)
        let high = try program.add(.constant, constant: overbought)
        let enter = try program.add(.lessThan, lhs: rsi, rhs: low)
        let exit = try program.add(.greaterThan, lhs: rsi, rhs: high)
        try program.setRule(.longEntry, entry: enter)
        try program.setRule(.longExit, entry: exit)
        return program
    }

    /// Close above the upper Bollinger band goes long, below the middle exits.
    public static func bollingerBreakout(period: Int32 = 20) throws -> StrategyProgram {
        var program = StrategyProgram()
        let upper = try program.add(.bollingerUpper, period: period)
        let middle = try program.add(.bollingerMiddle, period: period)
        let close = try program.add(.close)
        let enter = try program.add(.crossesAbove, lhs: close, rhs: upper)
        let exit = try program.add(.lessThan, lhs: close, rhs: middle)
        try program.setRule(.longEntry, entry: enter)
        try program.setRule(.longExit, entry: exit)
        return program
    }

    /// Trend filter plus trigger: EMA fast above EMA slow, and RSI below
    /// `entryRsi` for a pullback entry.
    public static func trendPullback(fast: Int32 = 21, slow: Int32 = 55,
                                     rsiPeriod: Int32 = 14,
                                     entryRsi: Double = 45) throws -> StrategyProgram {
        var program = StrategyProgram()
        let fastNode = try program.add(.ema, period: fast)
        let slowNode = try program.add(.ema, period: slow)
        let rsi = try program.add(.rsi, period: rsiPeriod)
        let threshold = try program.add(.constant, constant: entryRsi)
        let trend = try program.add(.greaterThan, lhs: fastNode, rhs: slowNode)
        let pullback = try program.add(.lessThan, lhs: rsi, rhs: threshold)
        let enter = try program.add(.and, lhs: trend, rhs: pullback)
        let exit = try program.add(.crossesBelow, lhs: fastNode, rhs: slowNode)
        try program.setRule(.longEntry, entry: enter)
        try program.setRule(.longExit, entry: exit)
        return program
    }
}
