"""Synthetic cache operations for both generator targets."""
from lifter import Lifter


def main():
    arm = Lifter(0, 'asm')
    portable = Lifter(0, 'c')
    for word, op, reg in [(0xd50b7e27, 'civac', 7), (0xd50b7a33, 'cvac', 19)]:
        code = arm.lift(word, 0).code
        assert f'dc {op}, %0' in code and f'c->x[{reg}]' in code and '"memory"' in code
        assert portable.lift(word, 0).code == '/* cache maintenance */'
    for target in (arm, portable):
        assert target.lift(0xd50b7523, 0).code == '/* cache maintenance */'  # IC IVAU
        assert target.lift(0xd5033bbf, 0).code == '__atomic_thread_fence(__ATOMIC_SEQ_CST);'  # DMB ISH
    for word in (0xd5033b9f, 0xd5033f9f):  # DSB ISH, DSB SY
        assert arm.lift(word, 0).code == '__asm__ volatile("dsb sy" ::: "memory");'
        assert portable.lift(word, 0).code == '__atomic_thread_fence(__ATOMIC_SEQ_CST);'
    print('PASS cache and barrier lifting')


if __name__ == '__main__':
    main()
