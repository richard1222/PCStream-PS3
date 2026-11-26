import ftplib, hashlib, os
SRC = r"C:\Users\nevin\Downloads\Apps\StreamPS3\stream-client\streamps3_client.pkg"
DST_DIR = "/dev_hdd0/packages"
DST_NAME = "streamps3_client.pkg"
TMP = r"C:\Users\nevin\Downloads\Apps\StreamPS3\stream-client\pkg-readback.tmp"

data = open(SRC, "rb").read()
want = hashlib.sha256(data).hexdigest()
print("local size", len(data), "sha256", want)

ftp = ftplib.FTP()
ftp.encoding = "latin-1"
ftp.connect("192.168.1.193", 21, timeout=30)
ftp.login()
ftp.cwd(DST_DIR)
with open(SRC, "rb") as f:
    ftp.storbinary("STOR " + DST_NAME, f)
print("uploaded")

with open(TMP, "wb") as f:
    ftp.retrbinary("RETR " + DST_NAME, f.write)
ftp.quit()
back = open(TMP, "rb").read()
got = hashlib.sha256(back).hexdigest()
print("readback size", len(back), "sha256", got)
print("MATCH" if got == want and len(back) == len(data) else "MISMATCH")
os.remove(TMP)
