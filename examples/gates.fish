# The basic logic gates. Each one is a few transistors in real hardware.
# Names before '->' are inputs. Names after it are outputs.
# A top-level assignment is "always on": the output follows the inputs at all times.

module and_gate(first_input bit, second_input bit) -> (result bit)
    result = first_input & second_input    # 1 only when both inputs are 1

module or_gate(first_input bit, second_input bit) -> (result bit)
    result = first_input | second_input    # 1 when at least one input is 1

module not_gate(input_value bit) -> (result bit)
    result = ~input_value                  # flips 0 to 1 and 1 to 0

# A header can span several lines inside its parentheses.
module exclusive_or_gate(
    first_input bit,
    second_input bit,
) -> (result bit)
    result = first_input ^ second_input    # 1 when the inputs are different

# The entry point: tries every input combination and checks each gate against its definition.
module main()
    var first_input bit
    var second_input bit
    and_result = and_gate(first_input, second_input)
    or_result = or_gate(first_input, second_input)
    not_result = not_gate(first_input)
    xor_result = exclusive_or_gate(first_input, second_input)

    print!("a b | and or xor | not a")
    for combination in [0, 3]
        first_input = combination[1]        # the two lowest bits of the counter
        second_input = combination[0]
        wait!(1)                            # give the gates a moment to settle
        print!("{first_input} {second_input} |  {and_result}   {or_result}   {xor_result}  |   {not_result}")
        assert!(and_result == (first_input & second_input), "and gate is wrong")
        assert!(or_result == (first_input | second_input), "or gate is wrong")
        assert!(xor_result == (first_input ^ second_input), "exclusive or gate is wrong")
        assert!(not_result == ~first_input, "not gate is wrong")
