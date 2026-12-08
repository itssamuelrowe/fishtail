# Fishtail

Fishtail is a small Python-inspired language for describing digital hardware. The compiler,
`fishc`, translates it into SystemVerilog and can simulate it. It is a learning tool: the
generated SystemVerilog is meant to be read, so you can compare it with the source line by line.

The name comes from Machapuchare ("fish tail"), a mountain in the Himalayas.

```
module half_adder(first_bit bit, second_bit bit) -> (sum bit, carry bit)
    sum = first_bit ^ second_bit
    carry = first_bit & second_bit
```

## Requirements

- A C++17 compiler (`g++`)
- [Icarus Verilog](https://steveicarus.github.io/iverilog/) for `fishc run` (`sudo apt install iverilog`)

## Build and run

```
g++ -std=c++17 -O2 -Wall -Wextra -o fishc fishc.cpp

./fishc run examples/counter.fish       # compile and simulate module main()
./fishc run examples/counter.fish --keep-sv   # also keep examples/counter.sv
./fishc examples/counter.fish           # only compile, writes examples/counter.sv
./fishc examples/counter.fish -o -      # print the SystemVerilog to the terminal
```

`fishc run` starts at `module main()`. The generated SystemVerilog goes in a temporary directory
that is removed afterwards, unless you pass `--keep-sv`. It exits with a non-zero code if compilation fails or an
`assert!` fails. Files without a `main` can be simulated with a hand-written SystemVerilog
testbench: `./fishc run design.fish --testbench design_tb.sv`.

## Hardware and software are different

A `.fish` file describes hardware. Hardware has no starting point and no order of execution, so
every module is a circuit that exists and runs all the time.

| | Regular module | `module main()` |
|---|---|---|
| Meaning | A circuit | A test script |
| Lines | Always on, in any order | Run in order over simulated time |
| Ports | Yes | None |
| Becomes hardware | Yes | No, it is simulation only |

A module call such as `count = counter(system_clock, reset)` builds one copy of that circuit. In
`main`, all calls are built first, then the other statements run in order. A loop in `main` runs
over time. It does not build more circuits.

## The language

Blocks are made by indentation only. There are no colons. Comments start with `#`.

### Modules

```
module full_adder(first_bit bit, second_bit bit, carry_in bit) -> (sum bit, carry_out bit)
    first_sum, first_carry = half_adder(first_bit, second_bit)
    sum, second_carry = half_adder(first_sum, carry_in)
    carry_out = first_carry | second_carry
```

- Parameters before `->` are inputs and the names after it are outputs, each written `name type`.
- A header may span several lines inside its parentheses.
- A call builds a copy of a module. It must be the whole right-hand side of an assignment.
  Keyword arguments work: `half_adder(first_bit=a, second_bit=b)`.
- Modules must be defined before they are used.
- A name assigned at the top level for the first time becomes a signal, and its width is inferred.

### Types

`bit` and `clock` are one bit. `u1` to `u4096` are unsigned numbers of that many bits.

### Logic that has no memory

A top-level assignment is always on, like a wire. Use `comb` for `if` logic. Every branch must
assign every signal, otherwise the hardware would need memory.

```
module multiplexer(select bit, first_input u8, second_input u8) -> (chosen u8)
    comb
        if select
            chosen = second_input
        else
            chosen = first_input
```

### Logic that remembers

An `on` block changes only at the rising edge of a clock. A signal assigned in an `on` block is a
register and must be declared, either as a return value or with `var name type`.

```
module counter(system_clock clock, reset bit) -> (count u8)
    on system_clock
        if reset
            count = 0
        else
            count = count + 1
```

### Expressions

From loosest to tightest binding, in the same order as Python:
`or`, `and`, `not`, `== != < > <= >=`, `|`, `^`, `&`, `<< >>`, `+ -`, `*`, `~`.

- Numbers: `42`, `0xFF` (8 bits), `0b1010` (4 bits), or `8'hFF`.
- `True` and `False` are one-bit values. `x[3]` selects one bit of a signal.
- A result is as wide as its widest operand, and addition wraps around. A value can be stored in a
  wider signal. Storing it in a narrower one is an error.
- `and`, `or` and `not` are logical (true or false). `&`, `|`, `^` and `~` work on bits.

### Testing with `main`

```
module main()
    var system_clock clock
    var reset bit
    count = counter(system_clock, reset)

    reset = 1
    tick!(system_clock)
    reset = 0
    for step in [1, 14]
        tick!(system_clock)
        print!("time={time} count={count}")
        assert!(count == step, "the count should be {step}")
```

Macros end in `!`. They only work inside `main` and never become hardware.

| Macro | What it does |
|---|---|
| `print!("x={x}")` | Prints a line. `{x:b}` is binary, `{x:h}` is hex, `{time}` is the simulation time, `{{` is a literal brace. |
| `wait!(n)` | Lets `n` time units pass. |
| `tick!(clock)` | Raises and lowers a clock once (10 time units). |
| `assert!(condition, "message")` | Counts a check and reports a failure. The message is optional. |
| `finish!()` | Ends the simulation. This also happens at the end of `main`. |

Loops: `repeat 14` repeats a block. `for step in [1, 14]` also gives a loop variable, using
interval notation: `[` and `]` include an end, `(` and `)` leave it out.

| Interval | Values |
|---|---|
| `[1, 14]` | 1 to 14 |
| `[0, 14)` | 0 to 13 |
| `(0, 14]` | 1 to 14 |
| `(0, 14)` | 1 to 13 |

Inside `main`, a `var` may be a `clock`, and every `var` starts at 0.

## Examples

| File | What it shows |
|---|---|
| `examples/gates.fish` | AND, OR, NOT and exclusive-OR gates |
| `examples/adders.fish` | A half adder, and a full adder built from two of them |
| `examples/multiplexer.fish` | Choosing one of two inputs |
| `examples/counter.fish` | A counter that remembers its value, used by another module |

Each file has its own `main` that checks the circuits, so `./fishc run examples/gates.fish` works.

`hello.sv` and `and_gate.sv` are plain SystemVerilog lessons written before the compiler.

## Limitations

- A file cannot use modules from another file. There is no `import` yet.
- No signed numbers, memories, arrays, bit-slice assignment, or state-machine syntax.
- Calls cannot be nested inside expressions. Assign the result to a name first.
- A `comb` block that does not assign a signal in every branch creates a latch, and the compiler
  does not warn about it.
- Names that clash with SystemVerilog keywords, and names starting with `fishc_`, are rejected.
