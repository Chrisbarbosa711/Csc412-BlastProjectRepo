import subprocess
import matplotlib.pyplot as plt
import time
import os

# We will test different record sizes at a fixed 5% loss
record_sizes = [256, 512, 1024]
loss_rate = 5
throughputs = []

if not os.path.exists("input.bin"):
    print("Error: input.bin not found.")
    exit(1)

os.makedirs("received", exist_ok=True)

print(f"Running tests at {loss_rate}% loss for different record sizes...")

for i, rsize in enumerate(record_sizes):
    print(f"Testing record size {rsize} bytes...")
    
    # Force kill old processes
    os.system("pkill -9 receiver; pkill -9 garbler; pkill -9 sender")
    time.sleep(0.5)
    
    recv_port = str(9300 + i)
    garb_port = str(9400 + i)
    
    recv_proc = subprocess.Popen(["./receiver", "127.0.0.1", recv_port, "received"], 
                                 stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    garb_proc = subprocess.Popen(["./garbler", garb_port, "127.0.0.1", recv_port, str(loss_rate)], 
                                 stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    
    time.sleep(2) 
    
    try:
        # Pass the rsize variable into the command
        result = subprocess.run(["./sender", "127.0.0.1", garb_port, "input.bin", "test.bin", str(rsize), "1000"], 
                                capture_output=True, text=True, timeout=30)
        
        found_data = False
        for line in result.stdout.split('\n'):
            if line.startswith("RESULT"):
                parts = line.split()
                for part in parts:
                    if part.startswith("data_goodput_mbps="):
                        mbps = float(part.split('=')[1])
                        throughputs.append(mbps)
                        print(f"  -> Success! Throughput: {mbps:.2f} Mbps")
                        found_data = True
        
        if not found_data:
            print(f"  -> Failed for size {rsize}.")
            throughputs.append(0)
            
    except subprocess.TimeoutExpired:
        print(f"  -> Timed out for size {rsize}.")
        throughputs.append(0)

    garb_proc.terminate()
    recv_proc.terminate()
    garb_proc.wait()
    recv_proc.wait()

# Plotting a Bar Chart
plt.figure(figsize=(8, 6))
bars = plt.bar([str(size) for size in record_sizes], throughputs, color=['#4C72B0', '#55A868', '#C44E52'])
plt.title(f'BLAST Throughput by Record Size ({loss_rate}% Packet Loss)')
plt.xlabel('Record Size (bytes)')
plt.ylabel('Throughput (Mbps)')
plt.grid(axis='y', linestyle='--', alpha=0.7)

# Add the exact numbers on top of the bars
for bar in bars:
    yval = bar.get_height()
    plt.text(bar.get_x() + bar.get_width()/2, yval + 0.5, round(yval, 2), ha='center', va='bottom')

plt.savefig('record_size_graph.png')
print("\nGraph saved as record_size_graph.png")
