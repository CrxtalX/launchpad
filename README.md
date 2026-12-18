# launchpad

This is my macos launchpad for Linux.

Because this is a very simple file, it may work on every DE and Distro and maybe even Windows/macOS, it has only been tested in
xfce4 arch linux.


Lets set it up:

1) Compile the code

Put the "Makefile" and the "launchpad.cpp" in the same folder
CD into that folder
Run these commands on your terminal:

make 
./launchpad

2) Run the file

Run ./launchpad to run the file 

3) Make it an application

cd in to ~/.local/share/applications
nano launchpad.desktop
and replace everything with this:

[Desktop Entry]
Type=Application
Name=Launchpad
Comment=macOS-style app launcher
Exec=PATH TO YOUR FOLDER/launchpad 
Icon=PATH TO YOUR ICON
Terminal=false
Categories=Utility; 

4) Add it as a keyboard shortcut

In xfce:
Go to keyboard
Applications Shortcuts 
Click the "Add+" button
paste PATH TO YOUR FOLDER/launchpad 
Press the button you wanna put it to
