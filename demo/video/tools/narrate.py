"""Generates the narration lines with ElevenLabs. The API key is read from the user's
ELEVENLABS_API_KEY environment variable (process or Windows user level) and never printed.
Run: python tools/narrate.py [voice name]"""
import os, sys, json, urllib.request

def api_key():
    k = os.environ.get('ELEVENLABS_API_KEY')
    if not k and os.name == 'nt':
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, 'Environment') as h:
            k = winreg.QueryValueEx(h, 'ELEVENLABS_API_KEY')[0]
    if not k: sys.exit('ELEVENLABS_API_KEY is not set')
    return k.strip()

LINES = [  # (id, start second in the video, text)
    ('n01', 0.4, "Today, a surgeon's case log travels between hospitals as a spreadsheet, by email."),
    ('n02', 5.8, "Patient names leak. And anyone can change a cell."),
    ('n03', 11.4, "With sqlite-ledger, one line of SQL turns the case log into an append-only ledger. No patient names. Every case is hashed into a tree."),
    ('n04', 20.6, "The receiving hospital keeps only the peaks. A few hashes."),
    ('n05', 24.9, "Then Doctor Okafor comes up three cases short of certification."),
    ('n06', 29.5, "So on Wednesday night, three new cases appear, dated last month."),
    ('n07', 36.4, "But the ledger records every write at the end, with its real time. The backdating is plain to see."),
    ('n08', 43.4, "Rewrite the file to hide it? The old peak no longer matches, and the check fails."),
    ('n09', 50.4, "Caught."),
    ('n10', 54.5, "One call names the changed entries. Another rewinds them, and the undo is logged too."),
    ('n11', 60.8, "sqlite-ledger. A tamper-evident audit trail for SQLite."),
]
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'assets', 'voice')

def call(url, key, body=None):
    req = urllib.request.Request(url, data=json.dumps(body).encode() if body else None,
                                 headers={'xi-api-key': key, 'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=120) as r:
        return r.read()

if __name__ == '__main__':
    key = api_key()
    want = sys.argv[1] if len(sys.argv) > 1 else None
    voices = json.loads(call('https://api.elevenlabs.io/v1/voices', key))['voices']
    names = [v['name'] for v in voices]
    pick = next((v for p in ([want] if want else ['George', 'Brian', 'Daniel', 'Alice']) for v in voices
                 if v['name'].lower().startswith(p.lower())), voices[0])
    print('voices available:', len(names), '| using:', pick['name'])
    os.makedirs(OUT, exist_ok=True)
    for i, (lid, _, text) in enumerate(LINES):
        body = {'text': text, 'model_id': 'eleven_multilingual_v2',
                'voice_settings': {'stability': 0.5, 'similarity_boost': 0.75},
                'previous_text': LINES[i - 1][2] if i else None,
                'next_text': LINES[i + 1][2] if i + 1 < len(LINES) else None}
        body = {k: v for k, v in body.items() if v is not None}
        audio = call(f"https://api.elevenlabs.io/v1/text-to-speech/{pick['voice_id']}?output_format=mp3_44100_128", key, body)
        open(os.path.join(OUT, lid + '.mp3'), 'wb').write(audio)
        print(lid, len(audio), 'bytes')
