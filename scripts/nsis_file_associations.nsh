; Installer page that asks which file types Orc Slicer should open.
; CMakeLists.txt includes this file where CPack's NSIS template lists the installer pages, and calls the macros
; at the end from the install and uninstall sections. The registry entries are the ones that
; GUI_App::associate_files writes, so keep ORC_PROG_ID and the executable name in step with it.

!include "LogicLib.nsh"
!include "nsDialogs.nsh"
!include "WinMessages.nsh"

!define ORC_PROG_ID "Orc.Slicer.1"
!define ORC_CLASSES "Software\Classes"
; The app moves these answers into its own settings when it next starts.
!define ORC_CHOICES "Software\Orc Slicer\FileAssociations"

Var OrcAssocAsked ; "1" once the page was answered; a silent install changes nothing
Var OrcAssoc3mf
Var OrcAssocStl
Var OrcAssocStep
Var OrcAssocDrc
Var OrcAssocBox3mf
Var OrcAssocBoxStl
Var OrcAssocBoxStep
Var OrcAssocBoxDrc

Page custom OrcAssocPage OrcAssocPageLeave

; Sets STATE to BST_CHECKED when Orc Slicer opens files with this extension now. Up to 1.2.1 it shared
; OrcaSlicer's " Orca.Slicer.1" entry, which counts only when it runs the program in our folder.
!macro OrcAssocRead EXT STATE
  StrCpy ${STATE} ${BST_UNCHECKED}
  ReadRegStr $0 HKCU "${ORC_CLASSES}\.${EXT}" ""
  ${If} $0 == "${ORC_PROG_ID}"
    StrCpy ${STATE} ${BST_CHECKED}
  ${ElseIf} $0 == " Orca.Slicer.1"
    ReadRegStr $0 HKCU "${ORC_CLASSES}\ Orca.Slicer.1\Shell\Open\Command" ""
    ${If} $0 == '"$INSTDIR\orca-slicer.exe" "%1"'
      StrCpy ${STATE} ${BST_CHECKED}
    ${EndIf}
  ${EndIf}
!macroend

!macro OrcAssocCheckbox TOP LABEL STATE BOX
  ${NSD_CreateCheckbox} 10u ${TOP} 100% 12u "${LABEL}"
  Pop ${BOX}
  ${NSD_SetState} ${BOX} ${STATE}
!macroend

Function OrcAssocPage
  ; Coming back to the page keeps the answers given before.
  ${If} $OrcAssocAsked != "1"
    !insertmacro OrcAssocRead "3mf" $OrcAssoc3mf
    !insertmacro OrcAssocRead "stl" $OrcAssocStl
    !insertmacro OrcAssocRead "step" $OrcAssocStep
    !insertmacro OrcAssocRead "drc" $OrcAssocDrc
  ${EndIf}

  !insertmacro MUI_HEADER_TEXT "File Associations" "Choose which files open in Orc Slicer."
  nsDialogs::Create 1018
  Pop $0
  ${If} $0 == error
    Abort
  ${EndIf}

  ${NSD_CreateLabel} 0 0 100% 12u "Open these files in Orc Slicer when you double-click them:"
  Pop $0
  !insertmacro OrcAssocCheckbox 18u "3MF files (.3mf)" $OrcAssoc3mf $OrcAssocBox3mf
  !insertmacro OrcAssocCheckbox 33u "STL files (.stl)" $OrcAssocStl $OrcAssocBoxStl
  !insertmacro OrcAssocCheckbox 48u "STEP files (.step, .stp)" $OrcAssocStep $OrcAssocBoxStep
  !insertmacro OrcAssocCheckbox 63u "DRC files (.drc)" $OrcAssocDrc $OrcAssocBoxDrc
  ${NSD_CreateLabel} 0 86u 100% 36u "If you already chose a default app for one of these file types in Windows, Windows keeps that choice. To change it, right-click a file and choose Open with, then Choose another app."
  Pop $0
  nsDialogs::Show
FunctionEnd

Function OrcAssocPageLeave
  ${NSD_GetState} $OrcAssocBox3mf $OrcAssoc3mf
  ${NSD_GetState} $OrcAssocBoxStl $OrcAssocStl
  ${NSD_GetState} $OrcAssocBoxStep $OrcAssocStep
  ${NSD_GetState} $OrcAssocBoxDrc $OrcAssocDrc
  StrCpy $OrcAssocAsked "1"
FunctionEnd

; Leaves the extension alone when another program has it.
!macro OrcAssocRemove EXT
  ReadRegStr $0 HKCU "${ORC_CLASSES}\.${EXT}" ""
  ${If} $0 == "${ORC_PROG_ID}"
    DeleteRegValue HKCU "${ORC_CLASSES}\.${EXT}" ""
  ${EndIf}
!macroend

!macro OrcAssocWrite EXT STATE
  ${If} ${STATE} == ${BST_CHECKED}
    WriteRegStr HKCU "${ORC_CLASSES}\.${EXT}" "" "${ORC_PROG_ID}"
  ${Else}
    !insertmacro OrcAssocRemove "${EXT}"
  ${EndIf}
!macroend

!macro OrcAssocNotify
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)' ; SHCNE_ASSOCCHANGED
!macroend

!macro OrcAssocInstall
  ${If} $OrcAssocAsked == "1"
    WriteRegStr HKCU "${ORC_CLASSES}\${ORC_PROG_ID}" "" "Orc Slicer"
    WriteRegStr HKCU "${ORC_CLASSES}\${ORC_PROG_ID}\Shell\Open\Command" "" '"$INSTDIR\orc-slicer.exe" "%1"'
    !insertmacro OrcAssocWrite "3mf" $OrcAssoc3mf
    !insertmacro OrcAssocWrite "stl" $OrcAssocStl
    !insertmacro OrcAssocWrite "step" $OrcAssocStep
    !insertmacro OrcAssocWrite "stp" $OrcAssocStep
    !insertmacro OrcAssocWrite "drc" $OrcAssocDrc
    WriteRegDWORD HKCU "${ORC_CHOICES}" "3mf" $OrcAssoc3mf
    WriteRegDWORD HKCU "${ORC_CHOICES}" "stl" $OrcAssocStl
    WriteRegDWORD HKCU "${ORC_CHOICES}" "step" $OrcAssocStep
    WriteRegDWORD HKCU "${ORC_CHOICES}" "drc" $OrcAssocDrc
    !insertmacro OrcAssocNotify
  ${EndIf}
!macroend

; An update runs the old uninstaller silently before it asks, so a silent uninstall keeps the associations.
!macro OrcAssocUninstall
  ${IfNot} ${Silent}
    !insertmacro OrcAssocRemove "3mf"
    !insertmacro OrcAssocRemove "stl"
    !insertmacro OrcAssocRemove "step"
    !insertmacro OrcAssocRemove "stp"
    !insertmacro OrcAssocRemove "drc"
    DeleteRegKey HKCU "${ORC_CLASSES}\${ORC_PROG_ID}"
    DeleteRegKey HKCU "${ORC_CHOICES}"
    !insertmacro OrcAssocNotify
  ${EndIf}
!macroend
