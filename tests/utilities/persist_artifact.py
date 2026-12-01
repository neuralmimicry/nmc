import os
import json
from datetime import datetime

def persist_artifact(artifact_data, artifact_path):
    """
    Persist an artifact to the specified path.
    
    Args:
        artifact_data: Dictionary containing artifact data.
        artifact_path: Path where the artifact should be persisted.
    
    Returns:
        bool: True if artifact was persisted successfully, False otherwise.
    """
    try:
        # Ensure the directory exists
        os.makedirs(os.path.dirname(artifact_path), exist_ok=True)
        
        # Write the artifact data to the file
        with open(artifact_path, 'w') as f:
            json.dump(artifact_data, f, indent=2)
        
        # Verify that the file was created
        assert os.path.exists(artifact_path), f"Artifact should exist at {artifact_path}"
        
        return True
    except Exception as e:
        print(f"Error persisting artifact: {e}")
        return False

def load_artifact(artifact_path):
    """
    Load an artifact from the specified path.
    
    Args:
        artifact_path: Path where the artifact is stored.
    
    Returns:
        dict: Artifact data, or None if the artifact does not exist.
    """
    if not os.path.exists(artifact_path):
        return None
    
    try:
        with open(artifact_path, 'r') as f:
            artifact_data = json.load(f)
        
        return artifact_data
    except Exception as e:
        print(f"Error loading artifact: {e}")
        return None
