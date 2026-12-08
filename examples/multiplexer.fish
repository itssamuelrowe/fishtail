# A multiplexer picks one of two inputs. It is the hardware version of "if".
# 'comb' means combinational logic: the output depends only on the current inputs.
# Every branch must assign 'chosen', otherwise the hardware would need memory.

module multiplexer(select bit, first_input u8, second_input u8) -> (chosen u8)
    comb
        if select
            chosen = second_input
        else
            chosen = first_input

# The entry point: checks that 'select' picks the right input.
module main()
    var select bit
    var first_input u8
    var second_input u8
    chosen = multiplexer(select, first_input, second_input)

    first_input = 11
    second_input = 22

    select = 0
    wait!(1)
    print!("select={select} chosen={chosen}")
    assert!(chosen == first_input, "select 0 should pick the first input")

    select = 1
    wait!(1)
    print!("select={select} chosen={chosen}")
    assert!(chosen == second_input, "select 1 should pick the second input")
