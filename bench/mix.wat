;; xorshift64 feeding an FNV style hash: straight line i64 arithmetic.
(module
  (func (export "run") (param $n i32) (result i64)
    (local $x i64) (local $h i64)
    (local.set $x (i64.const 0x2545f4914f6cdd1d))
    (local.set $h (i64.const 0xcbf29ce484222325))
    (loop $again
      (local.set $x (i64.xor (local.get $x) (i64.shl (local.get $x) (i64.const 13))))
      (local.set $x (i64.xor (local.get $x) (i64.shr_u (local.get $x) (i64.const 7))))
      (local.set $x (i64.xor (local.get $x) (i64.shl (local.get $x) (i64.const 17))))
      (local.set $h (i64.mul (i64.xor (local.get $h) (local.get $x)) (i64.const 0x100000001b3)))
      (local.set $h (i64.rotl (local.get $h) (i64.and (local.get $x) (i64.const 31))))
      (br_if $again (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $h)))
