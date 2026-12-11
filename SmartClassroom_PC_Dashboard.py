""" 
PC dashboard for SmartClassroom_FreeRTOS_Improved.ino

Install dependency:
    py -m pip install pyserial

Run:
    py SmartClassroom_PC_Dashboard.py

Close Arduino IDE Serial Monitor before connecting here. A serial port
can normally be opened by only one application at a time.
"""

import queue
import threading
import tkinter as tk
from tkinter import ttk, messagebox

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    raise SystemExit("pyserial is missing. Install it with: py -m pip install pyserial")

BAUD_RATE = 115200


class SmartClassroomDashboard:
    def __init__(self, root):
        self.root = root
        self.root.title("Smart Classroom — ESP32 FreeRTOS Dashboard")
        self.root.geometry("1120x760")
        self.root.minsize(980, 680)

        self.serial_connection = None
        self.reader_thread = None
        self.stop_reader = threading.Event()
        self.incoming_lines = queue.Queue()

        self.occupancy = 0
        self.light_state = "OFF"
        self.mutex_state = "UNLOCKED"
        self.mutex_owner = "NONE"
        self.sensor_queue_count = 0
        self.movement_queue_count = 0
        self.dropped_sensor_events = 0
        self.scheduling_state = "Waiting for demonstration"

        self._build_ui()
        self.refresh_ports()
        self.root.after(100, self._process_incoming)
        self.root.protocol("WM_DELETE_WINDOW", self.close)

    def _build_ui(self):
        style = ttk.Style()
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass

        header = ttk.Frame(self.root, padding=(14, 12))
        header.pack(fill="x")
        ttk.Label(header, text="SMART CLASSROOM", font=("Segoe UI", 20, "bold")).pack(anchor="w")
        ttk.Label(header, text="ESP32 + FreeRTOS | CSE323 Operating System Design", font=("Segoe UI", 10)).pack(anchor="w")

        connection = ttk.LabelFrame(self.root, text="Serial connection", padding=10)
        connection.pack(fill="x", padx=14, pady=(0, 10))

        self.port_var = tk.StringVar()
        self.connection_status = tk.StringVar(value="Disconnected")
        self.port_combo = ttk.Combobox(connection, textvariable=self.port_var, width=22, state="readonly")
        self.port_combo.pack(side="left", padx=(0, 8))
        ttk.Button(connection, text="Refresh ports", command=self.refresh_ports).pack(side="left", padx=4)
        self.connect_button = ttk.Button(connection, text="Connect", command=self.connect)
        self.connect_button.pack(side="left", padx=4)
        ttk.Label(connection, textvariable=self.connection_status).pack(side="left", padx=12)
        ttk.Label(connection, text="Close Arduino Serial Monitor before connecting.", foreground="#9a5b00").pack(side="right")

        content = ttk.Frame(self.root, padding=(14, 0, 14, 12))
        content.pack(fill="both", expand=True)
        content.columnconfigure(0, weight=3)
        content.columnconfigure(1, weight=2)
        content.rowconfigure(0, weight=1)

        left = ttk.Frame(content)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 10))
        left.rowconfigure(0, weight=3)
        left.rowconfigure(1, weight=2)
        left.columnconfigure(0, weight=1)

        classroom_frame = ttk.LabelFrame(left, text="Live classroom visualization", padding=8)
        classroom_frame.grid(row=0, column=0, sticky="nsew", pady=(0, 10))
        classroom_frame.rowconfigure(0, weight=1)
        classroom_frame.columnconfigure(0, weight=1)
        self.classroom_canvas = tk.Canvas(classroom_frame, height=300, background="#f6f1e7", highlightthickness=1, highlightbackground="#c8c0b2")
        self.classroom_canvas.grid(row=0, column=0, sticky="nsew")
        self.draw_classroom()

        status_frame = ttk.LabelFrame(left, text="System status", padding=10)
        status_frame.grid(row=1, column=0, sticky="nsew")
        for col in range(3):
            status_frame.columnconfigure(col, weight=1)

        self.occupancy_var = tk.StringVar(value="0")
        self.light_var = tk.StringVar(value="OFF")
        self.mutex_var = tk.StringVar(value="UNLOCKED")
        self.owner_var = tk.StringVar(value="NONE")
        self.queue_var = tk.StringVar(value="Sensor 0/20 | Movement 0/10")
        self.dropped_var = tk.StringVar(value="0")
        self.scheduling_var = tk.StringVar(value=self.scheduling_state)

        self._status_card(status_frame, "Occupancy", self.occupancy_var, 0, 0, 22)
        self._status_card(status_frame, "Classroom light", self.light_var, 0, 1, 18)
        self._status_card(status_frame, "Mutex", self.mutex_var, 0, 2, 18)
        self._status_card(status_frame, "Mutex owner", self.owner_var, 1, 0, 12)
        self._status_card(status_frame, "Queue usage", self.queue_var, 1, 1, 10)
        self._status_card(status_frame, "Dropped sensor events", self.dropped_var, 1, 2, 14)

        right = ttk.Frame(content)
        right.grid(row=0, column=1, sticky="nsew")
        right.rowconfigure(2, weight=1)
        right.columnconfigure(0, weight=1)

        controls = ttk.LabelFrame(right, text="Demonstration controls", padding=10)
        controls.grid(row=0, column=0, sticky="ew", pady=(0, 10))
        controls.columnconfigure(0, weight=1)
        controls.columnconfigure(1, weight=1)

        ttk.Button(controls, text="M  |  Mutex lock demo", command=lambda: self.send_command("M")).grid(row=0, column=0, sticky="ew", padx=3, pady=4)
        ttk.Button(controls, text="P  |  Preemptive scheduling", command=lambda: self.send_command("P")).grid(row=0, column=1, sticky="ew", padx=3, pady=4)
        ttk.Button(controls, text="E  |  Simulate entry", command=lambda: self.send_command("E")).grid(row=1, column=0, sticky="ew", padx=3, pady=4)
        ttk.Button(controls, text="X  |  Simulate exit", command=lambda: self.send_command("X")).grid(row=1, column=1, sticky="ew", padx=3, pady=4)
        ttk.Label(controls, text="You can also use the real IR sensors.", foreground="#555555").grid(row=2, column=0, columnspan=2, sticky="w", padx=3, pady=(5, 0))

        scheduling = ttk.LabelFrame(right, text="Scheduling monitor", padding=10)
        scheduling.grid(row=1, column=0, sticky="ew", pady=(0, 10))
        ttk.Label(scheduling, textvariable=self.scheduling_var, wraplength=360).pack(anchor="w")
        ttk.Label(scheduling, text="Priority 4  HIGH  |  HighPriorityTask", foreground="#167a43").pack(anchor="w", pady=(6, 0))
        ttk.Label(scheduling, text="Priority 3         OccupancyTask / CommandTask").pack(anchor="w")
        ttk.Label(scheduling, text="Priority 2         LEDTask / SchedulingControllerTask").pack(anchor="w")
        ttk.Label(scheduling, text="Priority 1  LOW   |  MonitorTask / LowPriorityTask", foreground="#245c9c").pack(anchor="w")
        ttk.Label(scheduling, text="Higher numeric value = higher FreeRTOS priority.", foreground="#555555").pack(anchor="w", pady=(6, 0))

        log_frame = ttk.LabelFrame(right, text="Live event log", padding=8)
        log_frame.grid(row=2, column=0, sticky="nsew")
        log_frame.rowconfigure(0, weight=1)
        log_frame.columnconfigure(0, weight=1)
        self.log_text = tk.Text(log_frame, height=16, wrap="word", font=("Consolas", 9), state="disabled")
        self.log_text.grid(row=0, column=0, sticky="nsew")
        scrollbar = ttk.Scrollbar(log_frame, orient="vertical", command=self.log_text.yview)
        scrollbar.grid(row=0, column=1, sticky="ns")
        self.log_text.configure(yscrollcommand=scrollbar.set)

        footer = ttk.Label(self.root, text="Protocol: DASH / STATE / EVT / MUTEX / SCHED | 115200 baud", padding=(14, 0, 14, 10), foreground="#555555")
        footer.pack(anchor="w")

    def _status_card(self, parent, title, variable, row, col, font_size=14):
        frame = ttk.LabelFrame(parent, text=title, padding=8)
        frame.grid(row=row, column=col, sticky="nsew", padx=4, pady=4)
        ttk.Label(frame, textvariable=variable, font=("Segoe UI", font_size, "bold"), wraplength=180).pack(anchor="w")

    def refresh_ports(self):
        ports = [p.device for p in list_ports.comports()]
        self.port_combo["values"] = ports
        if ports and self.port_var.get() not in ports:
            self.port_var.set(ports[0])
        if not ports:
            self.port_var.set("")

    def connect(self):
        if self.serial_connection and self.serial_connection.is_open:
            self.disconnect()
            return

        port = self.port_var.get().strip()
        if not port:
            messagebox.showwarning("No serial port", "Select the ESP32 COM port first.")
            return

        try:
            self.serial_connection = serial.Serial(port, BAUD_RATE, timeout=0.2)
            self.serial_connection.reset_input_buffer()
        except Exception as exc:
            messagebox.showerror("Connection failed", str(exc))
            self.serial_connection = None
            return

        self.stop_reader.clear()
        self.reader_thread = threading.Thread(target=self._serial_reader, daemon=True)
        self.reader_thread.start()
        self.connection_status.set(f"Connected: {port} @ {BAUD_RATE}")
        self.connect_button.configure(text="Disconnect")
        self._append_log(f"[PC] Connected to {port} at {BAUD_RATE} baud.")

    def disconnect(self):
        self.stop_reader.set()
        if self.serial_connection:
            try:
                self.serial_connection.close()
            except Exception:
                pass
        self.serial_connection = None
        self.connection_status.set("Disconnected")
        self.connect_button.configure(text="Connect")
        self._append_log("[PC] Disconnected.")

    def _serial_reader(self):
        while not self.stop_reader.is_set():
            try:
                if not self.serial_connection or not self.serial_connection.is_open:
                    break
                raw = self.serial_connection.readline()
                if raw:
                    line = raw.decode("utf-8", errors="replace").strip()
                    if line:
                        self.incoming_lines.put(line)
            except Exception as exc:
                self.incoming_lines.put(f"[SERIAL ERROR] {exc}")
                break

    def send_command(self, command):
        if not self.serial_connection or not self.serial_connection.is_open:
            messagebox.showinfo("Not connected", "Connect to the ESP32 first.")
            return
        try:
            self.serial_connection.write((command + "\n").encode("ascii"))
            self._append_log(f"[PC COMMAND] Sent {command}")
        except Exception as exc:
            messagebox.showerror("Send failed", str(exc))

    def _process_incoming(self):
        while True:
            try:
                line = self.incoming_lines.get_nowait()
            except queue.Empty:
                break
            self._handle_line(line)
        self.root.after(100, self._process_incoming)

    def _handle_line(self, line):
        parts = line.split(",")
        kind = parts[0] if parts else ""

        try:
            if kind == "DASH" and len(parts) >= 3:
                self.occupancy = max(0, int(parts[1]))
                self.light_state = parts[2]
                self._update_status()
                self.draw_classroom()
                return

            if kind == "STATE" and len(parts) >= 6:
                self.mutex_state = "LOCKED" if parts[1] == "1" else "UNLOCKED"
                self.mutex_owner = parts[2]
                self.sensor_queue_count = int(parts[3])
                self.movement_queue_count = int(parts[4])
                self.dropped_sensor_events = int(parts[5])
                self._update_status()
                return

            if kind == "EVT" and len(parts) >= 4:
                event = parts[1]
                self.occupancy = max(0, int(parts[2]))
                self._update_status()
                self.draw_classroom()
                self.animate_student("ENTRY" if event == "ENTRY" else "EXIT")
                self._append_log(f"[STUDENT] {event} | occupancy={self.occupancy} | source={parts[3]}")
                return

            if kind == "MUTEX" and len(parts) >= 3:
                action = parts[1]
                task = parts[2]
                if action == "LOCKED":
                    self.mutex_state = "LOCKED"
                    self.mutex_owner = task
                    extra = f" effective priority={parts[3]}" if len(parts) > 3 else ""
                    self._append_log(f"[MUTEX] LOCKED by {task}{extra}")
                elif action == "UNLOCKED":
                    self.mutex_state = "UNLOCKED"
                    self.mutex_owner = "NONE"
                    self._append_log(f"[MUTEX] UNLOCKED by {task}")
                elif action == "REQUEST":
                    self._append_log(f"[MUTEX] {task} requesting the lock")
                elif action == "ACQUIRED":
                    wait = parts[3] if len(parts) > 3 else "?"
                    self._append_log(f"[MUTEX] {task} acquired lock after {wait} ms")
                self._update_status()
                return

            if kind == "SCHED" and len(parts) >= 2:
                action = parts[1]
                messages = {
                    "LOW_START": "LowPriorityTask started (priority 1, Core 1)",
                    "PREEMPT": "PREEMPTION: HighPriorityTask (priority 4) took the CPU",
                    "HIGH_DONE": "HighPriorityTask finished; low-priority task can resume",
                    "LOW_RESUME": "LowPriorityTask resumed after preemption",
                    "LOW_DONE": "LowPriorityTask finished",
                }
                self.scheduling_state = messages.get(action, line)
                self.scheduling_var.set(self.scheduling_state)
                self._append_log("[SCHED] " + self.scheduling_state)
                return

        except (ValueError, IndexError):
            pass

        # All ordinary Serial Monitor messages appear in the event log too.
        self._append_log(line)

    def _update_status(self):
        self.occupancy_var.set(str(self.occupancy))
        self.light_var.set(self.light_state)
        self.mutex_var.set(self.mutex_state)
        self.owner_var.set(self.mutex_owner)
        self.queue_var.set(f"Sensor {self.sensor_queue_count}/20 | Movement {self.movement_queue_count}/10")
        self.dropped_var.set(str(self.dropped_sensor_events))

    def _append_log(self, message):
        self.log_text.configure(state="normal")
        self.log_text.insert("end", message + "\n")
        self.log_text.see("end")
        # Keep the event log from growing without limit.
        line_count = int(self.log_text.index("end-1c").split(".")[0])
        if line_count > 600:
            self.log_text.delete("1.0", "100.0")
        self.log_text.configure(state="disabled")

    def draw_classroom(self):
        canvas = self.classroom_canvas
        canvas.delete("all")
        canvas.create_rectangle(85, 28, 500, 270, fill="#fffdf7", outline="#4f5965", width=3)
        canvas.create_text(292, 15, text="CLASSROOM", fill="#344054", font=("Segoe UI", 10, "bold"))

        # Entrance opening and direction labels.
        canvas.create_rectangle(80, 135, 92, 198, fill="#f6f1e7", outline="#f6f1e7")
        canvas.create_line(86, 135, 86, 198, fill="#16a34a", width=4)
        canvas.create_text(42, 153, text="ENTRY", fill="#16803c", font=("Segoe UI", 9, "bold"))
        canvas.create_line(25, 171, 76, 171, fill="#16803c", width=2, arrow="last")
        canvas.create_text(292, 43, text="BOARD", fill="#475467", font=("Segoe UI", 9, "bold"))
        canvas.create_rectangle(235, 50, 350, 68, fill="#245b43", outline="#245b43")

        # Desks.
        for x in (145, 250, 355):
            for y in (95, 175):
                canvas.create_rectangle(x, y, x + 62, y + 28, fill="#c99d70", outline="#8b6847", width=2)
                canvas.create_line(x + 8, y + 28, x + 8, y + 36, fill="#8b6847", width=2)
                canvas.create_line(x + 54, y + 28, x + 54, y + 36, fill="#8b6847", width=2)

        seats = [(160, 83), (265, 83), (370, 83), (160, 163), (265, 163), (370, 163),
                 (210, 225), (315, 225), (420, 225), (445, 105), (445, 185), (210, 120)]
        shown = min(self.occupancy, len(seats))
        for i in range(shown):
            x, y = seats[i]
            canvas.create_oval(x - 10, y - 10, x + 10, y + 10, fill="#3478c8", outline="#1f4e85", width=2)
            canvas.create_text(x, y, text=str(i + 1), fill="white", font=("Segoe UI", 8, "bold"))
        if self.occupancy > len(seats):
            canvas.create_text(420, 245, text=f"+{self.occupancy - len(seats)} more", fill="#344054", font=("Segoe UI", 9, "bold"))

        canvas.create_text(292, 288, text=f"Students inside: {self.occupancy}    |    Classroom light: {self.light_state}", fill="#344054", font=("Segoe UI", 10, "bold"))

    def animate_student(self, direction):
        canvas = self.classroom_canvas
        if direction == "ENTRY":
            start_x, end_x, step = 28, 120, 8
            color = "#16a34a"
        else:
            start_x, end_x, step = 120, 28, -8
            color = "#d97706"
        y = 205
        dot = canvas.create_oval(start_x - 10, y - 10, start_x + 10, y + 10, fill=color, outline="white", width=2)
        label = canvas.create_text(start_x, y - 22, text="STUDENT", fill=color, font=("Segoe UI", 8, "bold"))

        def move():
            coords = canvas.coords(dot)
            if not coords:
                return
            current_x = (coords[0] + coords[2]) / 2
            if (step > 0 and current_x >= end_x) or (step < 0 and current_x <= end_x):
                canvas.delete(dot)
                canvas.delete(label)
                return
            canvas.move(dot, step, 0)
            canvas.move(label, step, 0)
            self.root.after(35, move)

        move()

    def close(self):
        self.disconnect()
        self.root.destroy()


def main():
    root = tk.Tk()
    SmartClassroomDashboard(root)
    root.mainloop()


if __name__ == "__main__":
    main()

