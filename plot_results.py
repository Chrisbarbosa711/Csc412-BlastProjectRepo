import subprocess
import matplotlib.pyplot as plt
import time
import os

loss_rates = [0, 1, 2, 5, 10, 15, 20]
throughputs = []

if not os.path.exists("input.bin"):
    print("Error: input.bin not found.")
    exit(1)

os.makedirs("received", exist_ok=True)

print("Running tests... (This will take a minute)")
for i, loss in enumerate(loss_rates):
    print(f"\nTesting {loss}% loss...")
    
    # Force kill any stuck processes from previous loops
    os.system("pkill -9 receiver; pkill -9 garbler; pkill -9 sender")
    time.sleep(0.5)
    
    recv_port = str(9100 + i)
    garb_port = str(9200 + i)
    
    recv_proc = subprocess.Popen(["./receiver", "127.0.0.1", recv_port, "received"], 
                                 stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    garb_proc = subprocess.Popen(["./garbler", garb_port, "127.0.0.1", recv_port, str(loss)], 
                                 stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    
    time.sleep(2) 
    
    try:
        result = subprocess.run(["./sender", "127.0.0.1", garb_port, "input.bin", "test.bin", "1024", "1000"], 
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
            print("  -> Sender failed to connect.")
            throughputs.append(0)
            
    except subprocess.TimeoutExpired:
        print("  -> Sender timed out.")
        throughputs.append(0)

    garb_proc.terminate()
    recv_proc.terminate()
    garb_proc.wait()
    recv_proc.wait()

# Plotting
if len(throughputs) > 0:
    plt.figure(figsize=(10, 6))
    plt.plot(loss_rates, throughputs, marker='o', linestyle='-', color='b')
    plt.title('BLAST Protocol Throughput vs Packet Loss')
    plt.xlabel('Packet Loss Rate (%)')
    plt.ylabel('Throughput (Mbps)')
    plt.grid(True)
    plt.savefig('throughput_graph.png')
    print("\nGraph saved as throughput_graph.png")
else:
    print("No data was collected, cannot make graph.")
