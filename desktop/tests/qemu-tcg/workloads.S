.section .bench,"ax"
.balign 16
.global bench0
bench0:
0:
.rept 62
    add x0, x0, #1
.endr
    subs x1, x1, #1
    b.ne 0b
    ret

.balign 16
.global bench1
bench1:
1:  add x0, x0, #1
    subs x1, x1, #1
    b.ne 1b
    ret

.balign 16
.global bench2
bench2:
2:
.rept 15
    adds x0, x0, #1
.endr
    subs x1, x1, #1
    b.ne 2b
    ret

.balign 16
.global bench3
bench3:
    mov x2, #7
    mov x3, #11
3:
.rept 8
    add x0, x0, x2
    eor x2, x2, x3, lsl #3
    add x3, x3, #17
.endr
    subs x1, x1, #1
    b.ne 3b
    ret

.balign 16
.global bench4
bench4:
4:  add x0, x0, #1
    b 5f
5:  add x0, x0, #1
    b 6f
6:  add x0, x0, #1
    b 7f
7:  add x0, x0, #1
    b 8f
8:  add x0, x0, #1
    b 9f
9:  add x0, x0, #1
    b 10f
10: add x0, x0, #1
    b 11f
11: add x0, x0, #1
    subs x1, x1, #1
    b.ne 4b
    ret
