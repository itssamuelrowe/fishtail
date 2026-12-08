# An 8-bit counter. Logic under 'on' changes only at a clock tick (a rising edge),
# so the counter remembers its value between ticks.
module counter(system_clock clock, reset bit) -> (count u8)
    on system_clock
        if reset
            count = 0
        else
            count = count + 1

# Uses the counter and raises 'is_ten' when it reaches ten.
# current_value is created by the call and is 8 bits wide, like the counter's output.
module counter_with_detector(system_clock clock, reset bit) -> (is_ten bit)
    current_value = counter(system_clock, reset)
    is_ten = current_value == 10

# The entry point. It is a test, not hardware: its statements run in order over simulated time.
# Calling a module here builds that circuit. Calling 'counter' twice builds two counters.
module main()
    var system_clock clock
    var reset bit
    count = counter(system_clock, reset)
    is_ten = counter_with_detector(system_clock, reset)

    reset = 1
    tick!(system_clock)          # one full clock cycle, with reset held on
    reset = 0
    for step in [1, 14]
        tick!(system_clock)
        print!("time={time} count={count} is_ten={is_ten}")
        assert!(count == step, "the count should be {step}")
        assert!(is_ten == (count == 10), "is_ten should be on only when the count is 10")
