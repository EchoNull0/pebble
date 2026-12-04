;; 100x100 f64 matrix multiplication, repeated: float arithmetic and addressing.
(module
  (memory 4)
  (func $at (param $base i32) (param $i i32) (param $j i32) (result i32)
    (i32.add (local.get $base)
      (i32.shl (i32.add (i32.mul (local.get $i) (i32.const 100)) (local.get $j))
               (i32.const 3))))
  (func $init
    (local $k i32)
    (loop $fill
      (f64.store (i32.shl (local.get $k) (i32.const 3))
        (f64.div (f64.convert_i32_u (i32.rem_u (local.get $k) (i32.const 17))) (f64.const 16)))
      (br_if $fill (i32.lt_u (local.tee $k (i32.add (local.get $k) (i32.const 1)))
                             (i32.const 20000)))))
  (func $mul (result f64)
    (local $i i32) (local $j i32) (local $k i32) (local $sum f64) (local $trace f64)
    (loop $li
      (local.set $j (i32.const 0))
      (loop $lj
        (local.set $k (i32.const 0))
        (local.set $sum (f64.const 0))
        (loop $lk
          (local.set $sum (f64.add (local.get $sum)
            (f64.mul
              (f64.load (call $at (i32.const 0) (local.get $i) (local.get $k)))
              (f64.load (i32.add (i32.const 80000)
                (i32.shl (i32.add (i32.mul (local.get $k) (i32.const 100)) (local.get $j))
                         (i32.const 3)))))))
          (br_if $lk (i32.lt_u (local.tee $k (i32.add (local.get $k) (i32.const 1)))
                               (i32.const 100))))
        (f64.store (call $at (i32.const 160000) (local.get $i) (local.get $j)) (local.get $sum))
        (br_if $lj (i32.lt_u (local.tee $j (i32.add (local.get $j) (i32.const 1)))
                             (i32.const 100))))
      (local.set $trace (f64.add (local.get $trace)
        (f64.load (call $at (i32.const 160000) (local.get $i) (local.get $i)))))
      (br_if $li (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1)))
                           (i32.const 100))))
    (local.get $trace))
  (func (export "run") (param $n i32) (result f64)
    (local $total f64)
    (call $init)
    (loop $again
      (local.set $total (f64.add (local.get $total) (call $mul)))
      (br_if $again (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $total)))
