import ftplib, hashlib, os, socket, time, sys

SRC = r"C:\Users\nevin\Downloads\Apps\StreamPS3\stream-client\streamps3_client.pkg"
DST_DIR = "/dev_hdd0/packages"
DST_NAME = "streamps3_client.pkg"
TMP = r"C:\Users\nevin\Downloads\Apps\StreamPS3\stream-client\pkg-readback.tmp"

data = open(SRC, "rb").read()
want = hashlib.sha256(data).hexdigest()
print("local size", len(data), "sha256", want, flush=True)

deadline = time.time() + 600  # poll up to 10 minutes for the console
attempt = 0
while True:
    attempt += 1
    try:
        s = socket.create_connection(("192.168.1.193", 21), timeout=5)
        s.close()
        break
    except OSError as e:
        if time.time() > deadline:
            print("PS3 FTP still unreachable after 10 min of polling:", e, flush=True)
            sys.exit(2)
        print("attempt %d: PS3 not up yet (%s); waiting 20 s" % (attempt, e), flush=True)
        time.sleep(20)

print("PS3 FTP is up - staging", flush=True)
ftp = ftplib.FTP()
ftp.encoding = "latin-1"
ftp.connect("192.168.1.193", 21, timeout=30)
ftp.login()
ftp.cwd(DST_DIR)
with open(SRC, "rb") as f:
    ftp.storbinary("STOR " + DST_NAME, f)
print("uploaded", flush=True)

with open(TMP, "wb") as f:
    ftp.retrbinary("RETR " + DST_NAME, f.write)
ftp.quit()
back = open(TMP, "rb").read()
got = hashlib.sha256(back).hexdigest()
print("readback size", len(back), "sha256", got, flush=True)
print("MATCH" if got == want and len(back) == len(data) else "MISMATCH", flush=True)
os.remove(TMP)
