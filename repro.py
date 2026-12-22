import threading, time
from cereggii import AtomicDict

d = AtomicDict({42: 0})
stop = threading.Event()

def writer():
    i = 0
    while not stop.is_set():
        s = d.snapshot()
        d[42] = i
        del s
        i += 1

def reader():
    while not stop.is_set():
        _ = d[42]

t_w = threading.Thread(target=writer)
t_rs = [threading.Thread(target=reader) for _ in range(4)]
t_w.start()
for t in t_rs: t.start()
time.sleep(5)
stop.set()
t_w.join()
for t in t_rs: t.join()