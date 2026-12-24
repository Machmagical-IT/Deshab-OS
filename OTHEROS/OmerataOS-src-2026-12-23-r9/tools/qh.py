import socket, time, subprocess, os
IMG="/home/user/OmerataOS/out/omerata.img"; SOCK="/tmp/mon.sock"; SERIAL="/tmp/qserial.log"
T="/home/user/OmerataOS/tools"
QEMU=T+"/qemu/usr/bin/qemu-system-i386"
LIB=T+"/qemu/usr/lib/x86_64-linux-gnu:"+T+"/qemu/lib/x86_64-linux-gnu"
class Q:
    def __init__(self, smp=1, disk="ide", net=True, machine="pc", cpu=None, binary=None, usb=False, extra=None, vga="std", img=None):
        try: os.unlink(SOCK)
        except FileNotFoundError: pass
        open(SERIAL,"w").write("")
        env=dict(os.environ, LD_LIBRARY_PATH=LIB, QEMU_MODULE_DIR=T+"/qemu/usr/lib/x86_64-linux-gnu/qemu")
        cmd=[binary or QEMU,"-L",T+"/qemu/usr/share/qemu","-machine",machine,"-drive","file=%s,format=raw,if=%s,file.locking=off"%((img or IMG),disk),"-m","256"]
        if cpu: cmd += ["-cpu",cpu]
        if smp>1: cmd += ["-smp",str(smp),"-accel","tcg,thread=multi"]
        if net:
            cmd += ["-netdev","user,id=n0,guestfwd=tcp:10.0.2.100:8888-cmd:/home/user/OmerataOS/tools/proxy.sh",
                    "-device","e1000,netdev=n0","-object","filter-dump,id=f0,netdev=n0,file=/tmp/net.pcap"]
        if usb:
            cmd += ["-usb","-device","usb-tablet"]
        if extra:
            cmd += extra
        if vga: cmd += ["-vga",vga]
        cmd += ["-display","none","-monitor","unix:%s,server,nowait"%SOCK,"-serial","file:%s"%SERIAL,"-debugcon","file:/tmp/dbg.log"]
        self.p=subprocess.Popen(cmd,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,env=env)
        for _ in range(40):
            if os.path.exists(SOCK): break
            time.sleep(0.15)
        time.sleep(1.2)
        self.s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); self.s.connect(SOCK); time.sleep(0.3)
    def quit(self):
        try: self.s.close()
        except Exception: pass
        self.p.kill()
    def cmd(self,c): self.s.sendall((c+"\n").encode()); time.sleep(0.12)
    def shot(self,path,wait=1.0): self.cmd("screendump %s"%path); time.sleep(wait)
    def key(self,k,wait=0.3): self.cmd("sendkey %s"%k); time.sleep(wait)
    def click(self,wait=1.0):
        self.cmd("mouse_button 1"); time.sleep(0.06)
        self.cmd("mouse_button 0"); time.sleep(0.2)
    def move(self,dx,dy,wait=0.05): self.cmd("mouse_move %d %d"%(dx,dy)); time.sleep(wait)
    def pos(self):
        self.cmd("sendkey f5"); time.sleep(1.1)
        try: data=open(SERIAL).read().strip().splitlines()
        except FileNotFoundError: return None
        for line in reversed(data):
            if "debug: cursor" in line: return tuple(int(v) for v in line.split()[-2:])
        return None
    def move_to(self,x,y):
        cur=self.pos() or (512,384)
        for _ in range(4):
            dx,dy=x-cur[0],y-cur[1]
            if abs(dx)<=3 and abs(dy)<=3: break
            step=[]
            while dx or dy:
                sx=max(-6,min(6,dx)); sy=max(-6,min(6,dy)); step.append((sx,sy)); dx-=sx; dy-=sy
            for sx,sy in step: self.move(sx,sy,0.02)
            time.sleep(0.25); cur=self.pos() or cur
        return cur
