// Lesson 2: the hardware hello world. An AND gate plus a testbench.

// The design: this describes real hardware.
module and_gate (
  input  logic a,
  input  logic b,
  output logic y
);
  assign y = a & b;  // y is continuously driven by a AND b
endmodule

// The testbench: simulation-only code that pokes the design.
module and_gate_tb;
  logic a, b, y;

  and_gate dut (.a(a), .b(b), .y(y));  // dut = "device under test"

  initial begin
    for (int i = 0; i < 4; i++) begin
      {a, b} = i[1:0];  // try every input combination
      #1;               // wait 1 time unit so y can settle
      $display("a=%b b=%b -> y=%b", a, b, y);
    end
    $finish;
  end
endmodule
