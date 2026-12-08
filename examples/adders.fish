# Adding numbers with gates only.

# Adds two single bits. 1 + 1 = 10 in binary: sum is 0 and the carry is 1.
module half_adder(first_bit bit, second_bit bit) -> (sum bit, carry bit)
    sum = first_bit ^ second_bit
    carry = first_bit & second_bit

# Adds two bits plus a carry from the previous column, like long addition on paper.
# It is built from two half adders. Each call builds its own copy of the half adder
# in hardware. Names like first_sum are created by their first assignment.
module full_adder(first_bit bit, second_bit bit, carry_in bit) -> (sum bit, carry_out bit)
    first_sum, first_carry = half_adder(first_bit, second_bit)
    sum, second_carry = half_adder(first_sum, carry_in)
    carry_out = first_carry | second_carry

# The entry point: checks the full adder for all 8 input combinations.
module main()
    var first_bit bit
    var second_bit bit
    var carry_in bit
    var expected u2                         # two bits, so the carry is not lost
    sum, carry_out = full_adder(first_bit, second_bit, carry_in)

    print!("a b cin | sum cout")
    for combination in [0, 8)
        first_bit = combination[2]
        second_bit = combination[1]
        carry_in = combination[0]
        expected = first_bit + second_bit + carry_in
        wait!(1)
        print!("{first_bit} {second_bit}  {carry_in}  |  {sum}   {carry_out}")
        assert!(sum + 2 * carry_out == expected, "the adder gave the wrong answer")
