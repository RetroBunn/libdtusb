Testing the emulated DECtalk USB with JAWS
==========================================

This folder holds libdtusb's stand-ins for Access Solutions' DECtalk USB DLLs (dtusbd64.dll and dtusbd.dll), the speech modules, and scripts that install and remove them. Programs that support the DECtalk USB call those DLLs, so with them in place they should speak with the emulated unit. Nothing here installs a driver: the scripts only copy files, and uninstall.cmd puts everything back.

Extract the whole folder first, if it came as a zip file.

Steps 1 to 3 don't need JAWS running. If you're using JAWS in demo mode, which runs for 40 minutes at a time, do them first, so they use none of that time.


1. check-jaws.cmd

   Looks through JAWS's files for how it talks to the DECtalk USB, and for copies of Access Solutions' DLLs. It changes nothing. It can take a few minutes, and it ends by saying what it found.


2. say-hello.cmd

   Speaks one sentence through this folder's DLL, the way a program would: "DECtalk U S B ready", then "Hello. This is the emulated DECtalk USB." If you hear it, the DLL and the sound work on this computer. If not, stop here: say-report.txt says what went wrong.


3. install.cmd

   Windows asks for administrator rights. It copies:
   - dtusbd64.dll into C:\Windows\System32
   - dtusbd.dll into C:\Windows\SysWOW64
   - the speech modules and dtusb.ini into C:\ProgramData\libdtusb

   If one of Access Solutions' DLLs is already there, or inside JAWS's folders, it is saved in C:\ProgramData\libdtusb\backup first, and uninstall.cmd puts it back.

   Then run say-hello.cmd again. This time it uses the installed DLL, so its report should begin with C:\Windows\System32\dtusbd64.dll.


4. The JAWS test

   Start JAWS, add the DECtalk USB in the Synthesizer and Braille Manager, and switch to it (Insert+Ctrl+S selects a synthesizer).

   When JAWS first uses it, the emulated unit says "DECtalk U S B ready". Hearing that means JAWS loaded the DLL, even if nothing else works.

   If JAWS speaks with the DECtalk voice, try:
   - reading a document with Say All (Insert+Down Arrow), which needs the unit's index marks to come back at the right moments
   - stopping speech with Ctrl, in the middle of a long sentence
   - typing and arrowing quickly, so speech keeps being interrupted
   - changing the rate and pitch, and the voice
   - another language, if JAWS offers one for the DECtalk USB

   Note what works and what doesn't. Everything JAWS sends is recorded in C:\ProgramData\libdtusb\dtusbd.log, so the details aren't lost when JAWS closes.


5. Afterwards

   Close JAWS, then run uninstall.cmd. It leaves the log where it is.

   Keep these. They show what happened, if something needs looking into:
   - C:\ProgramData\libdtusb\dtusbd.log
   - check-report.txt, say-report.txt and install-report.txt, in this folder

   Then delete C:\ProgramData\libdtusb if you like.

   If JAWS never said "DECtalk U S B ready" and the log is missing or empty, JAWS did not load the DLL. check-report.txt should help explain why.
