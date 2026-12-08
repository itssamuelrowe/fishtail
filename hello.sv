// Lesson 1: simulation hello world.
// A "module" is the basic building block of a chip design.
module hello;

  // "initial" runs once when the simulation starts.
  // This is simulation-only code. It can't be turned into hardware.
  initial begin
    $display("Hello, world!");
    $finish;  // stop the simulator
  end

endmodule
