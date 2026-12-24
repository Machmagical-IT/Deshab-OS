# Interactive Windows guest session only. The agent brokers focus changes.
Add-Type -AssemblyName System.Windows.Forms
$form = New-Object Windows.Forms.Form
$form.Text = 'Deshab'
$form.Width = 270
$form.Height = 115
$form.TopMost = $true
$button = New-Object Windows.Forms.Button
$button.Dock = 'Fill'
$button.Text = 'Return to Deshab'
$button.Add_Click({
    $pipe = [IO.Pipes.NamedPipeClientStream]::new('.', 'DeshabFocus.v1', [IO.Pipes.PipeDirection]::InOut, [IO.Pipes.PipeOptions]::Asynchronous)
    try {
        $pipe.Connect(300)
        $pipe.WriteByte(1)
        $ack = [byte[]]::new(1)
        $task = $pipe.ReadAsync($ack, 0, 1)
        if (-not $task.Wait(1000) -or $task.Result -ne 1 -or $ack[0] -ne 1) {
            throw 'No focus acknowledgement'
        }
        $form.Text = 'Deshab'
    } catch {
        $form.Text = 'Focus agent unavailable - retry'
    } finally {
        $pipe.Dispose()
    }
})
$form.Controls.Add($button)
[void]$form.ShowDialog()
