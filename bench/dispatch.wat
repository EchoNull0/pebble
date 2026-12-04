;; A small virtual machine: br_table and call_indirect on every step.
(module
  (type $op (func (param i32) (result i32)))
  (table 4 funcref)
  (elem (i32.const 0) $inc $double $square $halve)
  (global $steps (mut i32) (i32.const 0))
  (func $inc (type $op) (i32.add (local.get 0) (i32.const 1)))
  (func $double (type $op) (i32.shl (local.get 0) (i32.const 1)))
  (func $square (type $op) (i32.mul (local.get 0) (local.get 0)))
  (func $halve (type $op) (i32.shr_u (local.get 0) (i32.const 1)))
  (func $pick (param i32) (result i32)
    (block $d (block $c (block $b (block $a
      (br_table $a $b $c $d (i32.and (local.get 0) (i32.const 3))))
      (return (i32.const 2)))
      (return (i32.const 0)))
      (return (i32.const 3)))
    (i32.const 1))
  (func (export "run") (param $n i32) (result i32)
    (local $acc i32)
    (loop $again
      (local.set $acc
        (call_indirect (type $op)
          (i32.add (local.get $acc) (local.get $n))
          (call $pick (i32.xor (local.get $n) (i32.shr_u (local.get $acc) (i32.const 5))))))
      (global.set $steps (i32.add (global.get $steps) (i32.const 1)))
      (br_if $again (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (i32.add (local.get $acc) (global.get $steps))))
