# VHS script: renders the screencast to video with no manual recording.
#   brew install vhs
#   vhs screencast/checkpoints.tape      -> screencast/checkpoints.mp4 (+ .gif)
Output screencast/checkpoints.mp4
Output screencast/checkpoints.gif

Set Shell "bash"
Set FontSize 18
Set Width 1400
Set Height 900
Set Padding 24
Set Theme "Builtin Dark"
Set TypingSpeed 40ms

Hide
Type "cd $(git rev-parse --show-toplevel) && clear" Enter
Show

Type "./screencast/screencast.sh" Sleep 500ms Enter
# the script types its own commands; wait until it has finished
Wait@15m /Every refcount checked/
Sleep 5s
